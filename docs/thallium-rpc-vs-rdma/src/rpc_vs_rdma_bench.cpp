// Standalone Thallium RPC-vs-RDMA transfer benchmark (independent of Copper).
//
// Two processes, normally on two nodes:  server (holds the data) and client
// (wants the data), the same direction as a Copper child reading from its parent.
//
// Modes, timed per transfer on the client with steady_clock:
//   rpc        client RPC(n) -> server replies with the n bytes serialized
//              inline (std::vector<char>, one binary_data() call, the same
//              wire path as Copper's byte_vector_serialization.h). Mercury
//              may internally move large replies with its own bulk transfer.
//   rdma_pull  client RPC(n) -> server replies with a bulk handle to its
//              buffer, registered ONCE at startup; client pulls n bytes
//              into its own buffer, also registered once. Two network
//              operations: this is the "reply carries a handle" design.
//   rdma_push  client sends a handle to its pre-registered buffer inside the
//              RPC; server pushes n bytes into it, then responds. One RPC,
//              same as tests/auxiliary/test4-rdma but in the read direction.
//   rdma_pull_reg  like rdma_pull, but the server registers (expose) the n
//              bytes per request and frees them after: shows registration cost.
//
// Address exchange is through a file on a shared filesystem, so MPI is not
// linked and does not touch the NIC.
//
// Usage:
//   server: rpc_vs_rdma_bench server <net> <addr_file>
//   client: rpc_vs_rdma_bench client <net> <addr_file> <out.csv> [max_bytes] [modes]
// modes is a comma list (default rpc,rdma_pull,rdma_push,rdma_pull_reg).

#include <thallium.hpp>
#include <thallium/serialization/stl/string.hpp>
#include <thallium/serialization/stl/vector.hpp>
#include <cereal/cereal.hpp>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace tl = thallium;
using clk = std::chrono::steady_clock;

// Wire payload for the rpc mode: one size tag + one bulk binary_data write,
// like Copper's std::vector<std::byte> serializer (no per-byte path).
struct Payload {
    std::vector<char> v;
    template <class A> void save(A& ar) const {
        ar(cereal::make_size_tag(static_cast<cereal::size_type>(v.size())));
        if(!v.empty()) ar(cereal::binary_data(v.data(), v.size()));
    }
    template <class A> void load(A& ar) {
        cereal::size_type n;
        ar(cereal::make_size_tag(n));
        v.resize(n);
        if(n) ar(cereal::binary_data(v.data(), n));
    }
};

static inline char pattern_byte(std::size_t i) {
    // Position-dependent so a shifted/truncated/zeroed buffer fails verification.
    return static_cast<char>((i * 2654435761u) >> 13);
}

static void fill_pattern(char* p, std::size_t n) {
    for(std::size_t i = 0; i < n; ++i) p[i] = pattern_byte(i);
}

static bool verify(const char* got, const char* expect, std::size_t n, std::string& why) {
    if(std::memcmp(got, expect, n) == 0) return true;
    for(std::size_t i = 0; i < n; ++i)
        if(got[i] != expect[i]) {
            std::ostringstream o;
            o << "first mismatch at byte " << i << " of " << n;
            why = o.str();
            return false;
        }
    return false;
}

static std::size_t env_size(const char* k, std::size_t d) {
    const char* v = std::getenv(k);
    return v ? std::strtoull(v, nullptr, 10) : d;
}

static constexpr std::size_t kServerMax = std::size_t(1) << 30;  // 1 GiB

// ---------------------------------------------------------------- server
static int run_server(const std::string& net, const std::string& addr_file) {
    const std::size_t max_bytes = env_size("BENCH_MAX_BYTES", kServerMax);
    tl::engine eng(net, THALLIUM_SERVER_MODE, true, 1);  // progress thread + 1 handler ES (Copper default -es 1)
    std::vector<char> buf(max_bytes);
    fill_pattern(buf.data(), buf.size());

    auto t0 = clk::now();
    std::vector<std::pair<void*, std::size_t>> seg{{buf.data(), buf.size()}};
    tl::bulk reg_once = eng.expose(seg, tl::bulk_mode::read_only);
    double reg_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    std::fprintf(stderr, "[server] registered %zu bytes once in %.3f ms\n", buf.size(), reg_ms);

    eng.define("bench_rpc", [&](const tl::request& req, std::uint64_t n) {
        Payload p;
        p.v.assign(buf.data(), buf.data() + n);  // copy, as Copper copies out of its cache entry
        req.respond(p);
    });
    eng.define("bench_pull", [&](const tl::request& req, std::uint64_t n) {
        (void)n;
        req.respond(reg_once);
    });
    // Per-request registration: the handle must stay valid until the client
    // has pulled, so keep it alive until the client's "done" RPC.
    std::vector<tl::bulk> live;
    tl::mutex live_mtx;
    eng.define("bench_pull_reg", [&](const tl::request& req, std::uint64_t n) {
        std::vector<std::pair<void*, std::size_t>> s{{buf.data(), static_cast<std::size_t>(n)}};
        tl::bulk b = eng.expose(s, tl::bulk_mode::read_only);
        {
            std::lock_guard<tl::mutex> g(live_mtx);
            live.push_back(b);
        }
        req.respond(b);
    });
    eng.define("bench_pull_reg_done", [&](const tl::request& req) {
        {
            std::lock_guard<tl::mutex> g(live_mtx);
            live.clear();  // deregisters
        }
        req.respond(0);
    });
    eng.define("bench_push", [&](const tl::request& req, tl::bulk& remote, std::uint64_t n) {
        tl::endpoint ep = req.get_endpoint();
        remote.on(ep).select(0, n) << reg_once.select(0, n);
        req.respond(0);
    });
    eng.define("bench_shutdown", [&](const tl::request& req) {
        req.respond(0);
        eng.finalize();
    });

    std::string self = static_cast<std::string>(eng.self());
    {
        std::string tmp = addr_file + ".tmp";
        std::ofstream f(tmp);
        f << self << "\n";
        f.close();
        std::rename(tmp.c_str(), addr_file.c_str());
    }
    std::fprintf(stderr, "[server] %s listening at %s\n", net.c_str(), self.c_str());
    eng.wait_for_finalize();
    return 0;
}

// ---------------------------------------------------------------- client
struct Stats { double min, p10, p50, p90, max, mean; };
static Stats stats(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    auto q = [&](double p) { return v[std::min(v.size() - 1, static_cast<std::size_t>(p * (v.size() - 1) + 0.5))]; };
    double mean = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    return {v.front(), q(0.10), q(0.50), q(0.90), v.back(), mean};
}

static int iters_for(std::size_t n) {
    if(const char* it = std::getenv("BENCH_ITERS")) return std::max(1, std::atoi(it));  // fixed count, e.g. multi-GB sizes
    if(n <= (64u << 10)) return 1000;
    if(n <= (1u << 20)) return 200;
    if(n <= (16u << 20)) return 50;
    if(n <= (128u << 20)) return 20;
    return 8;
}

static int run_client(const std::string& net, const std::string& addr_file, const std::string& out,
                      std::size_t max_bytes, const std::string& modes_csv) {
    std::string server_addr;
    for(int i = 0; i < 600 && server_addr.empty(); ++i) {
        std::ifstream f(addr_file);
        if(f) std::getline(f, server_addr);
        if(server_addr.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if(server_addr.empty()) { std::fprintf(stderr, "[client] no server address in %s\n", addr_file.c_str()); return 2; }

    tl::engine eng(net, THALLIUM_SERVER_MODE, true, 0);
    tl::endpoint srv = eng.lookup(server_addr);
    std::fprintf(stderr, "[client] %s -> server %s\n", static_cast<std::string>(eng.self()).c_str(), server_addr.c_str());

    tl::remote_procedure r_rpc = eng.define("bench_rpc");
    tl::remote_procedure r_pull = eng.define("bench_pull");
    tl::remote_procedure r_pull_reg = eng.define("bench_pull_reg");
    tl::remote_procedure r_pull_reg_done = eng.define("bench_pull_reg_done");
    tl::remote_procedure r_push = eng.define("bench_push");
    tl::remote_procedure r_shutdown = eng.define("bench_shutdown");

    std::vector<char> expect(max_bytes);
    fill_pattern(expect.data(), expect.size());
    std::vector<char> dst(max_bytes);
    std::vector<std::pair<void*, std::size_t>> seg{{dst.data(), dst.size()}};
    auto t0 = clk::now();
    tl::bulk local = eng.expose(seg, tl::bulk_mode::read_write);
    std::fprintf(stderr, "[client] registered %zu bytes once in %.3f ms\n", dst.size(),
                 std::chrono::duration<double, std::milli>(clk::now() - t0).count());

    const double timeout_ms = static_cast<double>(env_size("BENCH_TIMEOUT_MS", 120000));
    const auto tmo = std::chrono::milliseconds(static_cast<long>(timeout_ms));
    const bool corrupt = env_size("BENCH_CORRUPT", 0) != 0;

    std::vector<std::string> modes;
    { std::stringstream ss(modes_csv); std::string m; while(std::getline(ss, m, ',')) if(!m.empty()) modes.push_back(m); }

    // BENCH_SIZES (comma list of byte counts) overrides the default powers of two.
    std::vector<std::size_t> sizes;
    if(const char* list = std::getenv("BENCH_SIZES")) {
        std::stringstream ss(list); std::string t;
        while(std::getline(ss, t, ','))
            if(!t.empty()) {
                const std::size_t n = std::strtoull(t.c_str(), nullptr, 10);
                if(n == 0 || n > max_bytes) { std::fprintf(stderr, "[client] bad size %s\n", t.c_str()); return 2; }
                sizes.push_back(n);
            }
    } else {
        for(std::size_t n = 1; n <= max_bytes; n <<= 1) sizes.push_back(n);
    }

    std::ofstream csv(out);
    csv << "mode,bytes,iters,min_us,p10_us,p50_us,p90_us,max_us,mean_us,p50_GBps,verified,verify_note\n";
    int failures = 0;

    for(const auto& mode : modes) {
        for(std::size_t n : sizes) {
            const int iters = iters_for(n), warm = std::max(2, iters / 10);
            std::vector<double> us;
            us.reserve(iters);
            bool ok = true;
            std::string why;
            for(int it = -warm; it < iters; ++it) {
                const bool check = (it == -warm) || (it == iters - 1);
                if(check) std::memset(dst.data(), 0, n);  // so a no-op transfer cannot pass
                const char* got = dst.data();
                Payload p;
                auto a = clk::now();
                if(mode == "rpc") {
                    p = r_rpc.on(srv).timed(tmo, static_cast<std::uint64_t>(n)).as<Payload>();
                    got = p.v.data();
                    if(p.v.size() != n) { ok = false; why = "rpc size " + std::to_string(p.v.size()); }
                } else if(mode == "rdma_pull") {
                    tl::bulk rb = r_pull.on(srv).timed(tmo, static_cast<std::uint64_t>(n));
                    rb.on(srv).select(0, n).timed(timeout_ms) >> local.select(0, n);
                } else if(mode == "rdma_pull_reg") {
                    tl::bulk rb = r_pull_reg.on(srv).timed(tmo, static_cast<std::uint64_t>(n));
                    rb.on(srv).select(0, n).timed(timeout_ms) >> local.select(0, n);
                } else if(mode == "rdma_push") {
                    r_push.on(srv).timed(tmo, local, static_cast<std::uint64_t>(n));
                } else {
                    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
                    return 2;
                }
                auto b = clk::now();
                if(corrupt && n > 1) const_cast<char*>(got)[n / 2] ^= 0x5a;  // negative control: verify must fail
                if(mode == "rdma_pull_reg") r_pull_reg_done.on(srv).timed(tmo);  // outside the timed region
                if(it >= 0) us.push_back(std::chrono::duration<double, std::micro>(b - a).count());
                if(check && ok && !verify(got, expect.data(), n, why)) ok = false;
            }
            Stats s = stats(us);
            double gbps = (n / 1e9) / (s.p50 / 1e6);
            csv << mode << ',' << n << ',' << iters << ',' << s.min << ',' << s.p10 << ',' << s.p50 << ',' << s.p90 << ','
                << s.max << ',' << s.mean << ',' << gbps << ',' << (ok ? 1 : 0) << ',' << why << '\n';
            csv.flush();
            std::fprintf(stderr, "%-14s %11zu B  p50 %12.2f us  %8.3f GB/s  %s\n", mode.c_str(), n, s.p50, gbps,
                         ok ? "verified" : ("VERIFY FAIL: " + why).c_str());
            if(!ok) ++failures;
        }
    }
    r_shutdown.on(srv)();
    std::fprintf(stderr, "[client] done, verify failures=%d\n", failures);
    return failures ? 1 : 0;
}

int main(int argc, char** argv) {
    if(argc < 4) {
        std::fprintf(stderr, "usage: %s server <net> <addr_file>\n       %s client <net> <addr_file> <out.csv> [max_bytes] [modes]\n", argv[0], argv[0]);
        return 2;
    }
    std::string role = argv[1], net = argv[2], af = argv[3];
    try {
        if(role == "server") return run_server(net, af);
        if(role == "client" && argc >= 5) {
            std::size_t mx = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : kServerMax;
            std::string modes = argc >= 7 ? argv[6] : "rpc,rdma_pull,rdma_push,rdma_pull_reg";
            return run_client(net, af, argv[4], mx, modes);
        }
    } catch(const std::exception& e) {
        std::fprintf(stderr, "[%s] exception: %s\n", role.c_str(), e.what());
        return 3;
    }
    return 2;
}
