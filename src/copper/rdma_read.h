#ifndef COPPER_RDMA_READ_H
#define COPPER_RDMA_READ_H

// RDMA transport for forwarded file reads (child <- parent).
//
// Today a parent returns file bytes inside the RPC response. Measured on
// Aurora (2 nodes, cxi0, docs/thallium-rpc-vs-rdma/), that path tops out at
// 0.8-2 GB/s, while a Thallium bulk transfer reaches ~24 GB/s. Below about
// 4 KiB the RPC is faster, because RDMA needs a second network round trip.
//
// Protocol (push):
//   1. The child knows the file size from its metadata cache, allocates a
//      buffer of that size and exposes it write-only (Receiver).
//   2. It sends rpc_readfile_push(path, bulk handle, capacity).
//   3. The parent obtains the bytes as for rpc_readfile and calls deliver():
//      bytes that fit are pushed into the child's buffer and the reply
//      carries only the size; otherwise (file grew since the child's stat,
//      or the transfer failed) the bytes go inline in the reply.
//   4. The child calls collect(): an empty payload with a non-negative size
//      means "the data is in your buffer"; a non-empty payload is inline.
// So the child always gets the data in one round trip; there is no retry
// path. The reply type is the same as rpc_readfile's.
//
// Lifetime: the child's buffer must stay registered until the parent can no
// longer write to it. Callers hold the Receiver in a shared_ptr and keep it
// alive with any forward they abandon (see abandon_forward).

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/types.h>
#include <thallium.hpp>
#include <utility>
#include <vector>

namespace RdmaRead {

namespace tl = thallium;
using Reply = std::pair<ssize_t, std::vector<std::byte>>;

enum class Transport { inline_rpc, rdma_push };

// threshold_bytes == 0 disables RDMA. Without a known size (no metadata
// cached, or not a regular file) the child cannot size a buffer: inline.
inline Transport choose(const std::optional<std::uint64_t> expected_size, const std::uint64_t threshold_bytes) {
    if(threshold_bytes == 0 || !expected_size)
        return Transport::inline_rpc;
    return *expected_size >= threshold_bytes ? Transport::rdma_push : Transport::inline_rpc;
}

// Process-wide counters, logged at shutdown. Child side: pushed_reads,
// pushed_bytes, inline_replies. Parent side: served_pushes, served_inline.
struct Stats {
    std::atomic<long> pushed_reads{0};
    std::atomic<long long> pushed_bytes{0};
    std::atomic<long> inline_replies{0};
    std::atomic<long> served_pushes{0};
    std::atomic<long> served_inline{0};
};
inline Stats stats;

// Child side: a buffer of `capacity` bytes the parent may write into.
class Receiver {
    public:
    // tl::engine is a reference-counted handle; expose() is non-const.
    Receiver(tl::engine engine, const std::size_t capacity) : bytes_(capacity) {
        if(capacity == 0)
            throw std::invalid_argument("RDMA receiver needs a non-empty buffer");
        bulk_ = engine.expose({{bytes_.data(), bytes_.size()}}, tl::bulk_mode::write_only);
    }
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    const tl::bulk& handle() const {
        return bulk_;
    }
    std::uint64_t capacity() const {
        return bytes_.size();
    }
    // Deregisters the buffer and hands out its first `received` bytes without
    // copying. Call once, after the parent's reply arrived.
    std::vector<std::byte> take(const std::size_t received) {
        if(received > bytes_.size())
            throw std::length_error("RDMA reply larger than the receive buffer");
        bulk_ = tl::bulk();
        bytes_.resize(received);
        return std::move(bytes_);
    }

    private:
    std::vector<std::byte> bytes_;
    tl::bulk bulk_; // after bytes_: deregistered before the memory is freed
};

// Child side: turns the push RPC's reply into the read reply.
inline Reply collect(Reply reply, Receiver& receiver) {
    if(reply.first < 0)
        return reply;
    const auto size = static_cast<std::uint64_t>(reply.first);
    if(size == 0)
        return reply;
    if(!reply.second.empty()) {
        if(reply.second.size() != size)
            return Reply(-EIO, {});
        stats.inline_replies.fetch_add(1, std::memory_order_relaxed);
        return reply;
    }
    if(size > receiver.capacity())
        return Reply(-EIO, {});
    reply.second = receiver.take(size);
    stats.pushed_reads.fetch_add(1, std::memory_order_relaxed);
    stats.pushed_bytes.fetch_add(static_cast<long long>(size), std::memory_order_relaxed);
    return reply;
}

// Largest reply payload sent inline in an RPC response. Mercury moves a large
// response as one RMA "extra payload" transfer, and on cxi a single RMA over
// 4 GiB fails (fi_readmsg -EMSGSIZE); the failure surfaces on the child as a
// forward that never completes (job 9295605, 4.8 GB libtorch_cpu.so with
// -Q 0; reproduced in docs/thallium-rpc-vs-rdma/exps/04-large-files). 3 GiB
// inline was measured to work; 2 GiB leaves margin. Larger files are pushed
// in chunks, or, when they cannot be pushed, refused with -EFBIG so the
// reader falls back to the underlying filesystem.
inline constexpr std::uint64_t max_inline_bytes = std::uint64_t(2) << 30;
// Largest single RDMA transfer of a push (same 4 GiB per-RMA limit).
inline constexpr std::uint64_t max_push_chunk_bytes = std::uint64_t(1) << 30;

// Parent side: returns the reply for rpc_readfile_push. Never throws. When
// the bytes go inline although the status is a success, `inline_reason`
// says why (empty when they were pushed or the status is an error).
// `max_chunk` is a parameter so tests can exercise chunking with small files.
inline Reply deliver(tl::engine engine,
const tl::endpoint& receiver_ep,
const tl::bulk& remote,
const std::uint64_t capacity,
Reply fetched,
const double timeout_ms,
std::string& inline_reason,
const std::uint64_t max_chunk = max_push_chunk_bytes) noexcept {
    inline_reason.clear();
    if(fetched.first < 0)
        return Reply(fetched.first, {});
    const std::size_t size = fetched.second.size();
    if(size == 0)
        return Reply(0, {});
    if(size > capacity) {
        inline_reason = "file is " + std::to_string(size) + " bytes, receive buffer " + std::to_string(capacity);
    } else {
        try {
            tl::bulk local = engine.expose({{fetched.second.data(), size}}, tl::bulk_mode::read_only);
            const auto chunk = static_cast<std::size_t>(std::max<std::uint64_t>(1, max_chunk));
            for(std::size_t off = 0; off < size; off += chunk) {
                const std::size_t n = std::min(chunk, size - off);
                remote.on(receiver_ep).select(off, n).timed(timeout_ms) << local.select(off, n);
            }
            stats.served_pushes.fetch_add(1, std::memory_order_relaxed);
            return Reply(static_cast<ssize_t>(size), {});
        } catch(const tl::timeout&) {
            inline_reason = "RDMA push timed out after " + std::to_string(static_cast<long long>(timeout_ms)) + " ms";
        } catch(const std::exception& ex) {
            inline_reason = std::string("RDMA push failed: ") + ex.what();
        }
    }
    if(size > max_inline_bytes) {
        inline_reason += "; too large to reply inline, replying -EFBIG";
        return Reply(-EFBIG, {});
    }
    stats.served_inline.fetch_add(1, std::memory_order_relaxed);
    return Reply(static_cast<ssize_t>(size), std::move(fetched.second));
}

} // namespace RdmaRead

#endif // COPPER_RDMA_READ_H
