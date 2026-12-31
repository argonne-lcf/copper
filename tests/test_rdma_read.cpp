// RdmaRead (src/copper/rdma_read.h) against real Thallium in one process,
// on a single handler execution stream like cu_fuse -es 1. The "parent"
// handler serves rpc_readfile_push with RdmaRead::deliver; the "child" side
// exposes a Receiver, calls the RPC and RdmaRead::collect.
//
// Checks: the transport choice; that the bytes really arrive by RDMA (the
// raw reply payload is empty and the buffer holds the file), byte for byte;
// the inline fallback when the file outgrew the child's buffer; error and
// empty-file replies; and that a malformed reply is rejected.
#include "copper/rdma_read.h"
#include <thallium/serialization/stl/pair.hpp>
#include <thallium/serialization/stl/string.hpp>
#include <thallium/serialization/stl/vector.hpp>
#include "copper/byte_vector_serialization.h"
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unistd.h>

namespace tl = thallium;
#define CHECK(expr) do { if(!(expr)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while(0)
static void on_alarm(int) { const char m[] = "FAIL: hung\n"; (void)!write(2, m, sizeof m - 1); _exit(2); }

static std::vector<std::byte> pattern(std::size_t n, unsigned seed) {
    std::vector<std::byte> v(n);
    for(std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::byte>(((i + seed) * 2654435761u) >> 13);
    return v;
}

static void check_choose() {
    using RdmaRead::Transport;
    CHECK(RdmaRead::choose(std::nullopt, 4096) == Transport::inline_rpc);   // size unknown
    CHECK(RdmaRead::choose(4095, 4096) == Transport::inline_rpc);
    CHECK(RdmaRead::choose(4096, 4096) == Transport::rdma_push);
    CHECK(RdmaRead::choose(std::uint64_t(1) << 30, 4096) == Transport::rdma_push);
    CHECK(RdmaRead::choose(std::uint64_t(1) << 30, 0) == Transport::inline_rpc);  // 0 = disabled
}

int main(int argc, char** argv) {
    std::signal(SIGALRM, on_alarm);
    alarm(60);
    check_choose();
    const char* proto = argc > 1 ? argv[1] : "na+sm";
    tl::engine engine(proto, THALLIUM_SERVER_MODE, true, 1);

    // What the "parent" serves for each path: a status, or file bytes.
    std::map<std::string, RdmaRead::Reply> files;
    files["/big"] = RdmaRead::Reply(3 << 20, pattern(3 << 20, 1));
    files["/grew"] = RdmaRead::Reply(70000, pattern(70000, 2));
    files["/empty"] = RdmaRead::Reply(0, {});
    files["/missing"] = RdmaRead::Reply(-ENOENT, {});
    std::string last_reason;
    std::uint64_t chunk = RdmaRead::max_push_chunk_bytes;

    tl::remote_procedure push = engine.define("rpc_readfile_push",
    [&](const tl::request& req, const std::string& path, tl::bulk& remote, std::uint64_t capacity) {
        RdmaRead::Reply fetched = files.at(path);
        req.respond(RdmaRead::deliver(engine, req.get_endpoint(), remote, capacity, std::move(fetched), 10000, last_reason, chunk));
    });
    const tl::endpoint self = engine.lookup(static_cast<std::string>(engine.self()));

    // Returns (raw reply as received, collected reply).
    auto read = [&](const std::string& path, std::size_t capacity) {
        RdmaRead::Receiver receiver(engine, capacity);
        RdmaRead::Reply raw = push.on(self)(path, receiver.handle(), receiver.capacity());
        RdmaRead::Reply copy = raw;
        return std::make_pair(raw, RdmaRead::collect(std::move(copy), receiver));
    };

    {   // 3 MiB file, buffer sized from metadata: pushed, payload not inline.
        auto [raw, got] = read("/big", 3 << 20);
        CHECK(raw.first == (3 << 20) && raw.second.empty());
        CHECK(got.first == (3 << 20) && got.second == files["/big"].second);
        CHECK(last_reason.empty());
        CHECK(RdmaRead::stats.pushed_reads == 1 && RdmaRead::stats.served_pushes == 1);
        CHECK(RdmaRead::stats.pushed_bytes == (3 << 20));
    }
    {   // Chunked push (cxi limits one RMA to 4 GiB; Copper pushes 1 GiB chunks): 3 MiB in 1 MiB - 1 chunks.
        chunk = (1 << 20) - 1;
        auto [raw, got] = read("/big", 3 << 20);
        chunk = RdmaRead::max_push_chunk_bytes;
        CHECK(raw.first == (3 << 20) && raw.second.empty());
        CHECK(got.first == (3 << 20) && got.second == files["/big"].second);
        CHECK(last_reason.empty());
        CHECK(RdmaRead::stats.pushed_reads == 2 && RdmaRead::stats.served_pushes == 2);
    }
    {   // Buffer larger than the file (file shrank): the exact size comes back.
        auto [raw, got] = read("/big", 4 << 20);
        CHECK(raw.second.empty() && got.second == files["/big"].second);
    }
    {   // File grew past the child's buffer: one round trip, bytes inline.
        auto [raw, got] = read("/grew", 4096);
        CHECK(raw.first == 70000 && raw.second.size() == 70000);
        CHECK(got.second == files["/grew"].second);
        CHECK(last_reason.find("receive buffer 4096") != std::string::npos);
        CHECK(RdmaRead::stats.inline_replies == 1 && RdmaRead::stats.served_inline == 1);
    }
    {   // Inline limit sits below the 4 GiB per-RMA limit, push chunks too.
        CHECK(RdmaRead::max_inline_bytes < (std::uint64_t(4) << 30));
        CHECK(RdmaRead::max_push_chunk_bytes < (std::uint64_t(4) << 30));
    }
    {   // Empty file and error status pass through.
        auto [raw, got] = read("/empty", 4096);
        CHECK(got.first == 0 && got.second.empty());
        auto [raw2, got2] = read("/missing", 4096);
        CHECK(got2.first == -ENOENT && got2.second.empty());
    }
    {   // Malformed replies are rejected rather than trusted.
        RdmaRead::Receiver r(engine, 16);
        CHECK(RdmaRead::collect(RdmaRead::Reply(32, {}), r).first == -EIO);           // claims more than the buffer
        RdmaRead::Receiver r2(engine, 16);
        CHECK(RdmaRead::collect(RdmaRead::Reply(8, pattern(4, 0)), r2).first == -EIO); // inline size mismatch
    }
    std::printf("PASS: proto=%s pushed=%ld (%lld bytes) inline=%ld\n", proto, RdmaRead::stats.pushed_reads.load(),
                RdmaRead::stats.pushed_bytes.load(), RdmaRead::stats.inline_replies.load());
    engine.finalize();
    return 0;
}
