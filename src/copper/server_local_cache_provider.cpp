#include "server_local_cache_provider.h"
#include "../fs/error_status.h"
#include "../fs/blocking_offload.h"
#include "rdma_read.h"
#include "root_storage.h"
#include "../cache/bounded_wait.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include <optional>
#include <type_traits>
#include <thread>
#include <type_traits>
#include <abt.h>

#include "../metric/profiling.h"

namespace {
// The TTL map lock is an OS mutex taken from RPC handler ULTs: keep the
// critical section to map operations only; logging and profiling happen after
// the lock is released.
bool metadata_enoent_ttl_hit(const std::string& path_string) {
    enum class Hit { miss, serve, expired } hit = Hit::miss;
    {
        std::lock_guard guard(ServerLocalCacheProvider::md_enoent_ttl_cache_mtx);
        const auto ttl_entry = ServerLocalCacheProvider::md_enoent_ttl_cache.find(path_string);
        if(ttl_entry != ServerLocalCacheProvider::md_enoent_ttl_cache.end()) {
            const auto age = std::chrono::steady_clock::now() - ttl_entry->second;
            if(age < std::chrono::milliseconds(Constants::md_enoent_ttl_ms)) {
                hit = Hit::serve;
            } else {
                ServerLocalCacheProvider::md_enoent_ttl_cache.erase(ttl_entry);
                hit = Hit::expired;
            }
        }
    }
    if(hit == Hit::serve) {
        Profiling::record_md_ttl_serve(path_string);
        LOG(DEBUG, RPC_METADATA_TAG) << "serving metadata ENOENT from "
                                     << Constants::md_enoent_ttl_ms
                                     << "ms TTL cache for path: "
                                     << path_string << std::endl;
        return true;
    }
    if(hit == Hit::expired) Profiling::record_md_ttl_expire(path_string);
    return false;
}

void update_metadata_enoent_ttl(const std::string& path_string, const int status) {
    bool stored = false, cleared = false;
    {
        std::lock_guard guard(ServerLocalCacheProvider::md_enoent_ttl_cache_mtx);
        if(status == -ENOENT) {
            ServerLocalCacheProvider::md_enoent_ttl_cache[path_string] = std::chrono::steady_clock::now();
            stored = true;
        } else {
            cleared = ServerLocalCacheProvider::md_enoent_ttl_cache.erase(path_string) > 0;
        }
    }
    if(stored) {
        Profiling::record_md_ttl_store(path_string);
        LOG(DEBUG, RPC_METADATA_TAG) << "stored metadata ENOENT in "
                                     << Constants::md_enoent_ttl_ms
                                     << "ms TTL cache for path: "
                                     << path_string << std::endl;
    } else if(cleared) {
        Profiling::record_md_ttl_clear(path_string);
    }
}

long long parent_ready_deadline_ms() {
    // Same clock as ParentReadiness::ensure's default now_ms(); taken at the
    // start of the handler's parent path.
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count() +
           Constants::parent_ready_timeout_ms;
}

void storage_wait_step(const tl::engine& engine, int attempt);
long long tree_now_ms();
void abandon_forward(const tl::engine& engine, std::shared_ptr<tl::async_response> response,
                     std::shared_ptr<void> keep_alive = nullptr);

// Health checks call this from a plain OS thread, RPC handlers from ULTs:
// Argobots yield/sleep only work on a ULT, so an external thread sleeps.
void bounded_wait_step(const tl::engine& engine, const int attempt) {
    ABT_unit_type type = ABT_UNIT_TYPE_EXT;
    if(ABT_self_get_type(&type) == ABT_SUCCESS && type == ABT_UNIT_TYPE_THREAD)
        storage_wait_step(engine, attempt);
    else
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// One rpc_is_ready call bounded on Copper's own clock (see bounded_wait.h):
// returns the reply, rethrows Thallium errors/timeouts, and throws if Mercury
// never completes the call, after abandoning it to a reaper ULT.
bool rpc_is_ready_bounded(const tl::engine& engine, const tl::provider_handle& ph, const long long timeout_ms) {
    const auto outcome = BoundedWait::rpc_bounded(
    [&] {
        return std::make_shared<tl::async_response>(
        ServerLocalCacheProvider::rpc_is_ready.on(ph).timed_async(std::chrono::milliseconds(timeout_ms)));
    },
    [&](std::shared_ptr<tl::async_response> r) { abandon_forward(engine, std::move(r)); }, timeout_ms,
    [] { return tree_now_ms(); }, [&](const int attempt) { bounded_wait_step(engine, attempt); });
    if(!outcome.received)
        throw std::runtime_error("rpc_is_ready not completed by Mercury " +
                                 std::to_string(timeout_ms + BoundedWait::grace_ms(timeout_ms)) +
                                 " ms after a " + std::to_string(timeout_ms) + " ms timed call; abandoned");
    return outcome.value;
}

bool ensure_parent_provider_ready(const tl::engine& engine,
                                  const tl::endpoint& parent_endpoint,
                                  const std::string& parent_addr,
                                  const std::string& path_string,
                                  const long long deadline_ms) {
    const tl::provider_handle parent_ph(parent_endpoint, ServerLocalCacheProvider::provider_id);
    ParentReadiness::Hooks hooks;
    // Each probe is a timed RPC, so a parent that never answers cannot hold
    // parent_provider_ready_mtx past the deadline (timeouts surface as
    // tl::timeout, a std::exception).
    hooks.probe = [&](const long long timeout_ms) {
        try {
            const bool ready = rpc_is_ready_bounded(engine, parent_ph, timeout_ms);
            return ready ? ParentReadiness::Probe::ready : ParentReadiness::Probe::not_ready;
        } catch(const std::exception& ex) {
            LOG(WARNING, RPC_METADATA_TAG) << "parent readiness probe failed for path " << path_string
                                           << " via parent " << parent_addr << " (probe_timeout_ms="
                                           << timeout_ms << "): " << ex.what() << std::endl;
            return ParentReadiness::Probe::error;
        }
    };
    // Yields the ULT; std::this_thread::sleep_for would park the handler
    // execution stream and stall every other RPC on it.
    hooks.sleep_ms = [&](const long long ms) { tl::thread::sleep(engine, static_cast<double>(ms)); };
    hooks.on_retry = [&](const int attempts, const long long waited_ms, const long long next_sleep_ms) {
        if(attempts == 1 || attempts % 25 == 0) {
            LOG(INFO, RPC_METADATA_TAG) << "parent not ready yet for path " << path_string << " via parent "
                                        << parent_addr << ", waited " << waited_ms << " ms so far; attempts="
                                        << attempts << "; next_retry_sleep_ms=" << next_sleep_ms << std::endl;
        }
    };
    hooks.on_ready = [&](const int attempts, const long long waited_ms) {
        LOG(INFO, RPC_METADATA_TAG) << "parent readiness confirmed for path " << path_string << " at parent "
                                    << parent_addr << " after " << waited_ms * 1000 << " us across " << attempts
                                    << " probe(s)" << std::endl;
    };
    hooks.on_timeout = [&](const int attempts, const long long waited_ms) {
        LOG(ERROR, RPC_METADATA_TAG) << "timed out waiting for parent readiness for path " << path_string
                                     << " via parent " << parent_addr << " after " << waited_ms << " ms and "
                                     << attempts << " probe(s); max_wait_ms=" << Constants::parent_ready_timeout_ms
                                     << std::endl;
    };
    hooks.on_shared_failure = [&]() {
        LOG(ERROR, RPC_METADATA_TAG) << "parent readiness wait that covered this request already timed out; "
                                     << "failing path " << path_string << " via parent " << parent_addr
                                     << " without a new wait" << std::endl;
    };
    // A membership update (launcher dropped daemons that never became ready)
    // can remove this parent while we wait for it: stop waiting at once and let
    // the caller retry on the rebuilt tree instead of burning the whole budget.
    hooks.abandon = [&]() {
        const auto snap = ServerLocalCacheProvider::tree_state.current();
        return !snap->view.parent() || *snap->view.parent() != parent_addr;
    };
    hooks.on_abandon = [&]() {
        LOG(WARNING, RPC_METADATA_TAG)
        << "stopped waiting for parent " << parent_addr << " (path " << path_string
        << "): it is no longer this node's parent in the current tree view: "
        << ServerLocalCacheProvider::describe(*ServerLocalCacheProvider::tree_state.current()) << std::endl;
    };

    ParentReadiness::Config config;
    config.timeout_ms = Constants::parent_ready_timeout_ms;
    config.deadline_ms = deadline_ms;
    return ParentReadiness::ensure(ServerLocalCacheProvider::parent_provider_ready_gate, config, hooks);
}

// Storage calls from handler ULTs run on offload worker threads so a slow or
// hung filesystem call cannot park the handler execution stream (see
// fs/blocking_offload.h). Intentionally leaked: detached workers may still be
// inside a hung call at exit.
CopperOffload::BlockingOffload& storage_offload() {
    static auto* pool = new CopperOffload::BlockingOffload(
        static_cast<std::size_t>(Constants::storage_offload_threads),
        static_cast<std::size_t>(Constants::storage_offload_queue));
    return *pool;
}

// Yields the handler ULT between completion polls: first plain yields (fast
// calls finish within a few), then short Argobots-aware sleeps capped at 2 ms.
void storage_wait_step(const tl::engine& engine, const int attempt) {
    if(attempt < 16) {
        tl::thread::yield();
    } else {
        const double ms = std::min(2.0, 0.05 * static_cast<double>(1 << std::min(attempt - 16, 6)));
        tl::thread::sleep(engine, ms);
    }
}

// Runs the closure built by `make_op` on the offload pool, bounded by
// -storage_call_timeout_ms, and always returns a reply value: timed out ->
// -ETIMEDOUT, queue full / no worker -> -EAGAIN, exception or submission
// failure -> -EIO. Pool acquisition (first use constructs it), closure
// construction (path copy, shared flags) and std::function conversion all run
// inside RootStorage::guarded_reply's try block (review r8 finding 1), so a
// failure there also becomes -EIO. Arguments here capture only references,
// so evaluating them does not allocate. Non-done outcomes are logged at ERROR.
template <typename Reply, typename Payload, typename MakeOp>
Reply root_storage_reply(const tl::engine& engine, const char* what, const std::string& path_string,
                         MakeOp&& make_op) noexcept {
    return RootStorage::guarded_reply<Reply>(
        []() -> CopperOffload::BlockingOffload& { return storage_offload(); }, make_op,
        CopperOffload::steady_now_ms() + Constants::storage_call_timeout_ms,
        [&engine](const int attempt) { storage_wait_step(engine, attempt); },
        [](const int status) noexcept { return Reply(status, Payload{}); },
        [what, &path_string](CopperOffload::Outcome outcome, int status, const std::string& message) {
            const char* kind = outcome == CopperOffload::Outcome::timed_out  ? "did not finish within the deadline"
                               : outcome == CopperOffload::Outcome::rejected ? "rejected (offload queue full or no worker)"
                                                                             : "failed";
            LOG(ERROR) << "storage " << what << " for path: " << path_string << " " << kind << " (deadline "
                       << Constants::storage_call_timeout_ms << " ms); replying " << status
                       << (message.empty() ? "" : ": ") << message << std::endl;
        },
        [what, &path_string](const char* error) {
            LOG(ERROR) << "storage " << what << " for path: " << path_string
                       << " could not be started: " << error << "; replying " << -EIO << std::endl;
        });
}

void note_first_successful_parent_rpc(const char* rpc_name, const std::string& path_string) {
    const auto elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - ServerLocalCacheProvider::provider_start_time)
            .count();
    long long expected = -1;
    if(ServerLocalCacheProvider::first_successful_parent_rpc_after_us.compare_exchange_strong(expected, elapsed_us)) {
        LOG(INFO) << "first successful parent " << rpc_name
                  << " completed after " << elapsed_us
                  << " us since provider startup; path=" << path_string << std::endl;
    }
}

// ---------------------------------------------------------------------------
// Tree forwarding with failure detection and rebuild.
//
// A forward is a timed async RPC (-forward_rpc_timeout_ms, a safety bound).
// While it is outstanding the handler ULT polls for completion (yielding) and
// every -forward_stall_probe_ms sends the parent a short rpc_is_ready probe.
// Two failed probes in a row mean the parent is dead: the node failure is
// reported, the local view is rebuilt without it (tree_state.h), and the
// request is retried on the new parent. A request whose new view has no
// parent left reads the underlying filesystem (-failover_direct_storage 1,
// default) or fails with EIO. A parent that keeps answering probes is never
// failed over just for being slow.
// ---------------------------------------------------------------------------
long long tree_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::unique_ptr<tl::endpoint> lookup_peer(const tl::engine& engine, const std::string& addr) {
    // Address resolution only (no message is sent), as at startup.
    return std::make_unique<tl::endpoint>(engine.lookup(addr));
}

// true when the peer answered rpc_is_ready (with either value) in time.
bool probe_alive(const tl::endpoint& ep, const int timeout_ms, std::string* error) {
    try {
        const tl::provider_handle ph(ep, ServerLocalCacheProvider::provider_id);
        (void)rpc_is_ready_bounded(ep.get_engine(), ph, timeout_ms);
        return true;
    } catch(const std::exception& ex) {
        if(error)
            *error = ex.what();
        return false;
    }
}

bool probe_alive_twice(const tl::endpoint& ep, std::string* error) {
    return probe_alive(ep, Constants::health_probe_timeout_ms, error) ||
    probe_alive(ep, Constants::health_probe_timeout_ms, error);
}

std::atomic<long> abandoned_forwards{0};

// The response object of an abandoned forward is handed to an anonymous ULT
// that waits for its (bounded) timeout and then releases the Mercury handle;
// the handler that gave up does not wait. `keep_alive` (the RDMA receive
// buffer of a push forward) stays registered until then, so a late push from
// the parent never writes into freed memory.
void abandon_forward(const tl::engine& engine, std::shared_ptr<tl::async_response> response,
                     std::shared_ptr<void> keep_alive) {
    abandoned_forwards.fetch_add(1, std::memory_order_relaxed);
    try {
        engine.get_handler_pool().make_thread(
        [response, keep_alive]() {
            try {
                (void)response->wait();
            } catch(...) {
            }
        },
        tl::anonymous());
    } catch(const std::exception& ex) {
        // Could not create the reaper: keep the response alive forever rather
        // than block this handler in ~async_response.
        LOG(ERROR) << "could not start forward reaper: " << ex.what() << "; leaking response" << std::endl;
        new std::shared_ptr<tl::async_response>(std::move(response));
        new std::shared_ptr<void>(std::move(keep_alive));
    }
}

enum class ForwardResult { ok, parent_dead, timed_out, error };

// What one forward is about: the RPC, its log tag and the request path.
struct ForwardTarget {
    const tl::engine& engine;
    const tl::remote_procedure& rpc;
    const char* rpc_name;
    const char* tag;
    const std::string& path_string;
    // Non-zero: send rpc_readfile_push with a receive buffer of this many
    // bytes instead of `rpc` (reads only; see RdmaRead::choose).
    std::uint64_t rdma_capacity = 0;
};

// Only the startup parent goes through the startup readiness gate. Returns
// ok when the forward may proceed, otherwise why it may not.
ForwardResult wait_for_startup_parent(const ForwardTarget& t,
const tl::endpoint& ep,
const std::string& parent_addr,
const long long ready_deadline_ms,
std::string& reason) {
    if(parent_addr != ServerLocalCacheProvider::startup_parent_addr)
        return ForwardResult::ok;
    if(ensure_parent_provider_ready(t.engine, ep, parent_addr, t.path_string, ready_deadline_ms))
        return ForwardResult::ok;
    const auto now_snap = ServerLocalCacheProvider::tree_state.current();
    if(!now_snap->view.parent() || *now_snap->view.parent() != parent_addr) {
        reason = "parent removed from the tree by a membership update while waiting for it";
        return ForwardResult::parent_dead;
    }
    reason = "parent never became ready within " + std::to_string(Constants::parent_ready_timeout_ms) + " ms";
    return Constants::tree_rebuild ? ForwardResult::parent_dead : ForwardResult::error;
}

// With tree rebuild on, polls the outstanding forward and probes the parent
// every -forward_stall_probe_ms. Returns false (and abandons the response)
// when the parent stops answering probes; a slow but live parent is waited on.
bool await_forward_or_parent_death(const tl::engine& engine,
const tl::endpoint& ep,
std::shared_ptr<tl::async_response>& response,
const std::shared_ptr<RdmaRead::Receiver>& receiver,
std::string& reason) {
    if(!Constants::tree_rebuild)
        return true;
    long long next_probe = tree_now_ms() + Constants::forward_stall_probe_ms;
    for(int attempt = 0; !response->received(); ++attempt) {
        if(tree_now_ms() >= next_probe) {
            std::string probe_error;
            if(!probe_alive_twice(ep, &probe_error)) {
                reason = "parent stopped answering liveness probes while a forward was outstanding (" + probe_error + ")";
                abandon_forward(engine, std::move(response), receiver);
                return false;
            }
            next_probe = tree_now_ms() + Constants::forward_stall_probe_ms;
            attempt = 0;
        }
        storage_wait_step(engine, attempt);
    }
    return true;
}

// A forward failed with `failure`; if the parent also fails liveness probes
// it is dead (failover), otherwise the original failure stands.
ForwardResult classify_forward_failure(const tl::endpoint& ep, const ForwardResult failure, std::string& reason) {
    std::string probe_error;
    if(Constants::tree_rebuild && !probe_alive_twice(ep, &probe_error)) {
        reason += "; parent not answering liveness probes (" + probe_error + ")";
        return ForwardResult::parent_dead;
    }
    return failure;
}

// Starts one forward: the inline RPC, or the RDMA push variant with a fresh
// receive buffer per attempt (a failed-over retry never reuses a buffer an
// abandoned parent may still write to).
std::shared_ptr<tl::async_response> send_forward(const ForwardTarget& t,
const tl::provider_handle& ph,
std::shared_ptr<RdmaRead::Receiver>& receiver) {
    const auto timeout = std::chrono::milliseconds(Constants::forward_rpc_timeout_ms);
    if(t.rdma_capacity == 0)
        return std::make_shared<tl::async_response>(t.rpc.on(ph).timed_async(timeout, false, t.path_string));
    receiver = std::make_shared<RdmaRead::Receiver>(t.engine, t.rdma_capacity);
    return std::make_shared<tl::async_response>(ServerLocalCacheProvider::rpc_readfile_push.on(ph).timed_async(
    timeout, t.path_string, receiver->handle(), receiver->capacity()));
}

template <typename Reply> Reply unpack_forward(const tl::packed_data<>& data, RdmaRead::Receiver* receiver) {
    Reply reply = data;
    if constexpr(std::is_same_v<Reply, RdmaRead::Reply>) {
        if(receiver)
            return RdmaRead::collect(std::move(reply), *receiver);
    }
    return reply;
}

template <typename Reply>
ForwardResult
forward_once(const ForwardTarget& t, const std::string& parent_addr, const long long ready_deadline_ms, Reply& out, std::string& reason) {
    try {
        // Lease first: keeps every endpoint alive until all copies below are gone.
        EndpointCache<tl::endpoint>::Lease lease(ServerLocalCacheProvider::peer_endpoints);
        const tl::endpoint& ep = lease.get(parent_addr, [&t](const std::string& a) { return lookup_peer(t.engine, a); });
        const ForwardResult gate = wait_for_startup_parent(t, ep, parent_addr, ready_deadline_ms, reason);
        if(gate != ForwardResult::ok)
            return gate;
        const tl::provider_handle ph(ep, ServerLocalCacheProvider::provider_id);
        std::shared_ptr<RdmaRead::Receiver> receiver;
        auto response = send_forward(t, ph, receiver);
        if(!await_forward_or_parent_death(t.engine, ep, response, receiver, reason))
            return ForwardResult::parent_dead;
        try {
            out = unpack_forward<Reply>(response->wait(), receiver.get());
            return ForwardResult::ok;
        } catch(const tl::timeout&) {
            reason = "forward timed out after " + std::to_string(Constants::forward_rpc_timeout_ms) + " ms";
            return classify_forward_failure(ep, ForwardResult::timed_out, reason);
        } catch(const std::exception& ex) {
            reason = std::string("forward failed: ") + ex.what();
            return classify_forward_failure(ep, ForwardResult::error, reason);
        }
    } catch(const tl::timeout& ex) {
        reason = std::string("timeout: ") + ex.what();
        return ForwardResult::timed_out;
    } catch(const std::exception& ex) {
        // Lease refused (shutdown), lookup failure, request creation failure.
        reason = ex.what();
        return ForwardResult::error;
    }
}

// Logs a non-failover forward failure and returns the errno to reply with.
int forward_failure_status(const ForwardTarget& t,
const ForwardResult result,
const std::string& parent,
const CopperTree::Snapshot& snap,
const std::string& reason) {
    const int status = result == ForwardResult::timed_out ? -ETIMEDOUT : -EIO;
    LOG(ERROR, t.tag)
    << t.rpc_name << " for path " << t.path_string << " via parent " << ServerLocalCacheProvider::host_of(parent)
    << " (" << parent << ") epoch=" << snap.epoch << ": " << reason << "; replying " << status << std::endl;
    return status;
}

// Returns the parent's reply, a failure reply, or nullopt when no ancestor is
// left and the caller should read the underlying filesystem itself.
template <typename Reply, typename MakeFailure>
std::optional<Reply>
forward_with_failover(const ForwardTarget& t, std::shared_ptr<const CopperTree::Snapshot> snap, MakeFailure&& make_failure) {
    const long long ready_deadline_ms = parent_ready_deadline_ms();
    const std::size_t max_hops = snap->view.members.size() + 1;
    for(std::size_t hop = 0; hop <= max_hops; ++hop) {
        if(snap->view.is_root()) {
            if(Constants::failover_direct_storage) {
                ServerLocalCacheProvider::direct_storage_fallbacks.fetch_add(1, std::memory_order_relaxed);
                LOG(WARNING, t.tag) << "no live ancestor left for path " << t.path_string << " ("
                                    << ServerLocalCacheProvider::describe(*snap)
                                    << "); reading the underlying filesystem directly" << std::endl;
                return std::nullopt;
            }
            LOG(ERROR, t.tag) << "no live ancestor left for path " << t.path_string
                              << "; -failover_direct_storage 0, replying " << -EIO << std::endl;
            return make_failure(-EIO);
        }
        const std::string parent = *snap->view.parent();
        Reply reply{};
        std::string reason;
        const ForwardResult result = forward_once(t, parent, ready_deadline_ms, reply, reason);
        if(result == ForwardResult::ok)
            return reply;
        if(result != ForwardResult::parent_dead)
            return make_failure(forward_failure_status(t, result, parent, *snap, reason));
        ServerLocalCacheProvider::failovers.fetch_add(1, std::memory_order_relaxed);
        ServerLocalCacheProvider::report_node_failure(
        parent, std::string(t.rpc_name) + " path " + t.path_string + ": " + reason, "forward");
        auto next = ServerLocalCacheProvider::tree_state.current();
        if(next->generation == snap->generation || (next->view.parent() && *next->view.parent() == parent)) {
            LOG(ERROR, t.tag) << t.rpc_name << " for path " << t.path_string << ": parent " << parent
                              << " failed but the view did not change; replying " << -EHOSTUNREACH << std::endl;
            return make_failure(-EHOSTUNREACH);
        }
        LOG(WARNING, t.tag) << "retrying " << t.rpc_name << " for path " << t.path_string
                            << " on rebuilt tree: " << ServerLocalCacheProvider::describe(*next) << std::endl;
        snap = std::move(next);
    }
    return make_failure(-EHOSTUNREACH);
}
} // namespace

std::string ServerLocalCacheProvider::host_of(const std::string& addr) {
    for(const auto& pair : global_peer_pairs)
        if(pair.second == addr)
            return pair.first;
    return addr;
}

std::string ServerLocalCacheProvider::describe(const CopperTree::Snapshot& snap) {
    std::string out = "epoch=" + std::to_string(snap.epoch) + " generation=" + std::to_string(snap.generation) +
    " members=" + std::to_string(snap.view.members.size()) + " local_dead=[";
    for(std::size_t i = 0; i < snap.local_dead.size(); ++i)
        out += (i ? "," : "") + host_of(snap.local_dead[i]);
    out += "] ";
    if(!snap.member)
        return out + "evicted (not a member)";
    if(snap.view.is_root())
        return out + "role=root";
    out += "parent=" + host_of(*snap.view.parent()) + " ancestors=[";
    for(std::size_t i = 0; i < snap.view.ancestors.size(); ++i)
        out += (i ? "," : "") + host_of(snap.view.ancestors[i]);
    return out + "]";
}

bool ServerLocalCacheProvider::report_node_failure(const std::string& addr, const std::string& reason, const char* detected_by) {
    const bool changed = tree_state.mark_dead(addr);
    const auto snap = tree_state.current();
    if(!changed)
        return false;
    LOG(ERROR) << "NODE_FAILURE node=" << host_of(addr) << " addr=" << addr << " detected_by=" << detected_by
               << " reason=\"" << reason << "\"; rebuilt tree: " << describe(*snap) << std::endl;
    try {
        std::lock_guard<std::mutex> g(failure_reports_mtx);
        failure_reports.push_back(FailureReport{addr, reason, detected_by, tree_now_ms(), snap->generation,
        snap->view.parent() ? *snap->view.parent() : std::string()});
    } catch(...) {
    }
    return true;
}

namespace {
// Members must be the original address list with entries removed (order
// kept, no duplicates, nothing new); that is what keeps every parent at a
// lower original rank across epochs.
bool is_ordered_subset(const std::vector<std::string>& members, const std::vector<std::string>& original) {
    if(members.empty())
        return false;
    std::size_t pos = 0;
    for(const auto& m : members) {
        while(pos < original.size() && original[pos] != m)
            ++pos;
        if(pos == original.size())
            return false;
        ++pos;
    }
    return true;
}

ServerLocalCacheProvider::membership_return_type apply_membership(const std::uint64_t epoch, const std::vector<std::string>& members) {
    using Apply = CopperTree::TreeState::Apply;
    auto& state = ServerLocalCacheProvider::tree_state;
    switch(state.apply(epoch, members)) {
    case Apply::applied: return {0, ServerLocalCacheProvider::describe(*state.current())};
    case Apply::stale: return {1, "stale epoch; " + ServerLocalCacheProvider::describe(*state.current())};
    case Apply::not_member: return {2, "this node is not a member of epoch " + std::to_string(epoch)};
    case Apply::invalid: break;
    }
    return {-EINVAL, "invalid member list"};
}
} // namespace

void ServerLocalCacheProvider::rpcMembershipUpdate(const tl::request& req,
const std::uint64_t epoch,
const std::vector<std::string>& members) const {
    if(epoch == 0) { // query
        req.respond(membership_return_type{0, describe(*tree_state.current())});
        return;
    }
    const membership_return_type reply = is_ordered_subset(members, node_address_data) ?
    apply_membership(epoch, members) :
    membership_return_type{-EINVAL, "member list is not an ordered subset of the startup address book"};
    if(reply.first == 0 || reply.first == 2)
        LOG(WARNING) << "MEMBERSHIP_UPDATE epoch=" << epoch << " members=" << members.size() << ": " << reply.second << std::endl;
    req.respond(reply);
}

void ServerLocalCacheProvider::health_check_ancestors(const tl::engine& engine) {
    auto snap = tree_state.current();
    for(const auto& addr : snap->view.ancestors) {
        if(health_stop.load())
            return;
        std::string error;
        bool alive = false;
        try {
            EndpointCache<tl::endpoint>::Lease lease(peer_endpoints);
            const tl::endpoint& ep = lease.get(addr, [&engine](const std::string& a) { return lookup_peer(engine, a); });
            alive = probe_alive(ep, Constants::health_probe_timeout_ms, &error);
        } catch(const std::exception& ex) {
            if(peer_endpoints.closed())
                return;
            error = ex.what();
        }
        int misses = 0;
        {
            std::lock_guard<std::mutex> g(health_misses_mtx);
            misses = alive ? (health_misses.erase(addr), 0) : ++health_misses[addr];
        }
        health_checks.fetch_add(1, std::memory_order_relaxed);
        if(!alive) {
            LOG(WARNING) << "health check: ancestor " << host_of(addr) << " missed probe " << misses << "/"
                         << Constants::health_fail_threshold << " (" << error << ")" << std::endl;
            if(misses >= Constants::health_fail_threshold) {
                report_node_failure(
                addr, "missed " + std::to_string(misses) + " consecutive health probes (" + error + ")", "health_check");
                std::lock_guard<std::mutex> g(health_misses_mtx);
                health_misses.erase(addr);
                return; // next sweep checks the new ancestors
            }
        }
    }
}

void ServerLocalCacheProvider::rpcIsReady(const tl::request& req) const {
    req.respond(provider_ready.load());
}

namespace {
// ---------------------------------------------------------------------------
// Path RPCs (rpc_lstat, rpc_readfile, rpc_readdir) share one request flow,
// serve_path_rpc(): local cache -> (segment root) underlying filesystem, or
// (non-root) coalesced forward to the parent with failover -> cache admission
// -> reply. Each *Ops struct holds only what differs between the three.
// ---------------------------------------------------------------------------
enum class Source { local_cache, negative_ttl, storage, parent, coalesced };

template <typename Reply> struct Fetched {
    Reply reply;
    Source source;
};

// Leader/follower coalescing of concurrent parent RPCs for one path
// (BLOCK_REDUNDANT_RPCS); without it every request is its own leader.
class CoalescedPath {
    public:
#ifdef BLOCK_REDUNDANT_RPCS
    CoalescedPath(PathStatusCache& table, const std::string& path) : table_(table), request_(table.begin(path)) {
    }
    bool follower() const {
        return !request_.is_leader();
    }
    ssize_t wait() {
        return table_.wait(request_);
    }
    void complete(const ssize_t status) {
        if(request_.is_leader())
            table_.complete(request_, status);
    }

    private:
    PathStatusCache& table_;
    PathStatusCache::Request request_;
#else
    CoalescedPath(PathStatusCache&, const std::string&) {
    }
    bool follower() const {
        return false;
    }
    ssize_t wait() {
        return 0;
    }
    void complete(ssize_t) {
    }
#endif
};

struct LstatOps {
    using Reply = ServerLocalCacheProvider::lstat_return_type;
    static constexpr const char* name = "rpc_lstat";
    static constexpr const char* tag = RPC_METADATA_TAG;
    static const tl::remote_procedure& rpc() {
        return ServerLocalCacheProvider::rpc_lstat;
    }
    static PathStatusCache& coalesce_table() {
        return CacheTables::md_path_status_cache_table;
    }
    // Bytes of RDMA receive buffer for forwarding `path` (0 = inline RPC).
    static std::uint64_t forward_rdma_capacity(const std::string&) {
        return 0;
    }
    static Reply failure(const int status) {
        return Reply(status, std::vector<std::byte>{});
    }
    static bool coalesced_ok(const ssize_t status) {
        return status == Constants::fs_operation_success;
    }
    static bool cacheable(const Reply& r) {
        return r.first == static_cast<int>(Constants::fs_operation_success);
    }

    static std::optional<Reply> cached_reply(const ssize_t status, const std::string& path) {
        const auto entry = CacheTables::md_cache_table.get(path);
        if(!entry)
            return std::nullopt;
        return Reply(static_cast<int>(status), entry->get_vec());
    }
    // Metadata is served from the cache for both intermediate and final
    // requests; a recent ENOENT is served from the negative TTL cache.
    static std::optional<Fetched<Reply>> lookup_local(const std::string& path, bool /*dest*/) {
        if(auto hit = cached_reply(Constants::fs_operation_success, path))
            return Fetched<Reply>{std::move(*hit), Source::local_cache};
        if(metadata_enoent_ttl_hit(path))
            return Fetched<Reply>{failure(-ENOENT), Source::negative_ttl};
        return std::nullopt;
    }
    static void cache_put(const std::string& path, const Reply& r) {
        CacheTables::md_cache_table.put_force(path, CuStat{r.second});
    }
    static void note_reply(const std::string& path, const Reply& r, const Source source) {
        if(source != Source::negative_ttl)
            update_metadata_enoent_ttl(path, r.first);
    }
    static Reply read_storage(const tl::engine& engine, const std::string& path_string) {
        const Reply reply = root_storage_reply<Reply, std::vector<std::byte>>(engine, "stat", path_string, [&path_string] {
            return [path = path_string]() -> Reply {
                CuStat cu_stat;
                if(lstat(path.c_str(), cu_stat.get_st()) == -1)
                    return Reply(-errno, std::vector<std::byte>(0));
                return Reply(Constants::fs_operation_success, cu_stat.get_vec());
            };
        });
        const int saved_errno = -reply.first;
        if(saved_errno == ENOENT) {
            // Python and Conda startup probe many optional paths. Missing-path
            // metadata lookups are expected and should not look like failures.
            LOG(DEBUG, tag) << "storage stat for path: " << path_string << " returned with errno: " << saved_errno << std::endl;
        } else if(saved_errno > 0 && saved_errno != ETIMEDOUT && saved_errno != EAGAIN && saved_errno != EIO) {
            LOG(ERROR) << "storage stat for path: " << path_string << " returned with errno: " << saved_errno << std::endl;
        }
        return reply;
    }
};

struct ReadOps {
    using Reply = ServerLocalCacheProvider::read_return_type;
    static constexpr const char* name = "rpc_readfile";
    static constexpr const char* tag = RPC_DATA_TAG;
    static const tl::remote_procedure& rpc() {
        return ServerLocalCacheProvider::rpc_readfile;
    }
    static PathStatusCache& coalesce_table() {
        return CacheTables::data_path_status_cache_table;
    }
    // Bytes of RDMA receive buffer for forwarding `path` (0 = inline RPC).
    // Sized from this node's cached lstat: a regular file at or above the
    // RDMA threshold is pushed by the parent into a buffer of that size.
    static std::uint64_t forward_rdma_capacity(const std::string& path) {
        const auto md = CacheTables::md_cache_table.get(path);
        if(!md || !S_ISREG(md->get_st()->st_mode))
            return 0;
        const auto size = static_cast<std::uint64_t>(md->get_st()->st_size);
        return RdmaRead::choose(size, Constants::rdma_threshold_bytes) == RdmaRead::Transport::rdma_push ? size : 0;
    }
    static Reply failure(const int status) {
        return Reply(status, std::vector<std::byte>{});
    }
    static bool coalesced_ok(const ssize_t status) {
        return status >= 0;
    }
    static bool cacheable(const Reply& r) {
        return CopperError::is_success(r.first);
    }

    static std::optional<Reply> cached_reply(const ssize_t status, const std::string& path) {
        const auto entry = CacheTables::data_cache_table.get(path);
        if(!entry)
            return std::nullopt;
        return Reply(status, *entry);
    }
    // Final (dest) reads always go to the source so the client sees fresh data.
    static std::optional<Fetched<Reply>> lookup_local(const std::string& path, const bool dest) {
        if(dest)
            return std::nullopt;
        const auto entry = CacheTables::data_cache_table.get(path);
        if(!entry)
            return std::nullopt;
        return Fetched<Reply>{Reply(static_cast<ssize_t>(entry->size()), *entry), Source::local_cache};
    }
    static void cache_put(const std::string& path, const Reply& r) {
        CacheTables::data_cache_table.put_force(path, std::vector<std::byte>(r.second));
    }
    static void note_reply(const std::string&, const Reply&, Source) {
    }
    static Reply read_storage(const tl::engine& engine, const std::string& path_string) {
        // read_ent_file throws on open/fstat/read errors; the worker turns that
        // into -EIO, so the offload only adds -ETIMEDOUT / -EAGAIN, and -EIO
        // for a failed submission.
        return root_storage_reply<Reply, std::vector<std::byte>>(engine, "read", path_string, [&path_string] {
            return [path = path_string]() -> Reply {
                try {
                    auto bytes = Util::read_ent_file(path);
                    const auto size = static_cast<ssize_t>(bytes.size());
                    return Reply(size, std::move(bytes));
                } catch(const std::exception& e) {
                    LOG(WARNING, tag) << e.what() << std::endl;
                    return Reply(-EIO, std::vector<std::byte>(0));
                }
            };
        });
    }
};

struct ReaddirOps {
    using Reply = ServerLocalCacheProvider::readdir_return_type;
    static constexpr const char* name = "rpc_readdir";
    static constexpr const char* tag = RPC_READDIR_TAG;
    static const tl::remote_procedure& rpc() {
        return ServerLocalCacheProvider::rpc_readdir;
    }
    static PathStatusCache& coalesce_table() {
        return CacheTables::tree_path_status_cache_table;
    }
    // Bytes of RDMA receive buffer for forwarding `path` (0 = inline RPC).
    static std::uint64_t forward_rdma_capacity(const std::string&) {
        return 0;
    }
    static Reply failure(const int status) {
        return Reply(status, std::vector<std::string>{});
    }
    static bool coalesced_ok(const ssize_t status) {
        return status == Constants::fs_operation_success;
    }
    static bool cacheable(const Reply& r) {
        return r.first == static_cast<int>(Constants::fs_operation_success);
    }

    static std::optional<Reply> cached_reply(const ssize_t status, const std::string& path) {
        const auto entry = CacheTables::tree_cache_table.get(path);
        if(!entry)
            return std::nullopt;
        return Reply(static_cast<int>(status), *entry);
    }
    static std::optional<Fetched<Reply>> lookup_local(const std::string& path, const bool dest) {
        if(dest)
            return std::nullopt;
        if(auto hit = cached_reply(Constants::fs_operation_success, path))
            return Fetched<Reply>{std::move(*hit), Source::local_cache};
        return std::nullopt;
    }
    static void cache_put(const std::string& path, const Reply& r) {
        CacheTables::tree_cache_table.put_force(path, std::vector<std::string>(r.second));
    }
    static void note_reply(const std::string&, const Reply&, Source) {
    }
    static Reply read_storage(const tl::engine& engine, const std::string& path_string) {
        // opendir/readdir/closedir run together on one worker (RAII DIR handle).
        // The opendir-vs-readdir flag only selects the log level; it is atomic
        // because a timed-out worker may still set it after we read it. It is
        // allocated inside the guarded preparation (make_op); assigning a
        // shared_ptr is noexcept, and a null flag (preparation failed) reads
        // as false.
        std::shared_ptr<std::atomic<bool>> opendir_failed;
        const Reply reply =
        root_storage_reply<Reply, std::vector<std::string>>(engine, "readdir", path_string, [&path_string, &opendir_failed] {
            auto flag = std::make_shared<std::atomic<bool>>(false);
            opendir_failed = flag;
            return [path = path_string, flag]() -> Reply {
                auto listing = RootStorage::list_directory(path);
                flag->store(listing.opendir_failed, std::memory_order_relaxed);
                if(listing.status != 0)
                    return Reply(listing.status, std::vector<std::string>(0));
                return Reply(Constants::fs_operation_success, std::move(listing.entries));
            };
        });
        log_storage_errno(path_string, -reply.first, opendir_failed && opendir_failed->load(std::memory_order_relaxed));
        return reply;
    }
    static void log_storage_errno(const std::string& path_string, const int saved_errno, const bool from_opendir) {
        if(from_opendir && (saved_errno == ENOENT || saved_errno == ENOTDIR)) {
            LOG(DEBUG, tag) << "storage opendir for path: " << path_string << " returned with errno: " << saved_errno << std::endl;
        } else if(from_opendir) {
            LOG(WARNING) << "failed to passthrough readdir" << std::endl;
            LOG(ERROR) << "storage opendir for path: " << path_string << " returned with errno: " << saved_errno
                       << std::endl;
        } else if(saved_errno > 0 && saved_errno != ETIMEDOUT && saved_errno != EAGAIN && saved_errno != EIO) {
            // (offload timeouts/rejections/failures were logged by root_storage_reply)
            LOG(ERROR) << "storage readdir for path: " << path_string << " returned with errno: " << saved_errno
                       << std::endl;
        }
    }
};

// A follower of a coalesced request reads what the leader cached.
template <typename Ops> typename Ops::Reply reply_from_coalesced(const ssize_t status, const std::string& path) {
    if(!Ops::coalesced_ok(status))
        return Ops::failure(static_cast<int>(status));
    auto entry = Ops::cached_reply(status, path);
    return entry ? std::move(*entry) : Ops::failure(-EIO);
}

// Cache miss: segment roots read the underlying filesystem; other nodes
// forward to the parent (one tree snapshot per request, swapped atomically
// on rebuild) and fall back to the filesystem when no ancestor is left.
template <typename Ops>
Fetched<typename Ops::Reply>
fetch_from_tree(const tl::engine& engine, const std::string& path, std::optional<CoalescedPath>& coalesced) {
    using Reply = typename Ops::Reply;
    auto snap = ServerLocalCacheProvider::tree_state.current();
    if(snap->view.is_root())
        return {Ops::read_storage(engine, path), Source::storage};
    coalesced.emplace(Ops::coalesce_table(), path);
    if(coalesced->follower()) {
        LOG(DEBUG, Ops::tag) << "not first to request path_string, waiting on cache entry..." << std::endl;
        return {reply_from_coalesced<Ops>(coalesced->wait(), path), Source::coalesced};
    }
    const ForwardTarget target{engine, Ops::rpc(), Ops::name, Ops::tag, path, Ops::forward_rdma_capacity(path)};
    std::optional<Reply> forwarded = forward_with_failover<Reply>(target, std::move(snap), &Ops::failure);
    if(!forwarded)
        return {Ops::read_storage(engine, path), Source::storage};
    if(CopperError::is_success(forwarded->first))
        note_first_successful_parent_rpc(Ops::name, path);
    return {std::move(*forwarded), Source::parent};
}

template <typename Ops>
void admit_to_cache(const std::string& path, const typename Ops::Reply& reply, const bool cached) {
    if(cached) {
        LOG(DEBUG, Ops::tag) << Ops::name << " response already cached" << std::endl;
    } else if(Ops::cacheable(reply)) {
        LOG(DEBUG, Ops::tag) << "caching intermediate " << Ops::name << " response" << std::endl;
        Ops::cache_put(path, reply);
    } else {
        LOG(DEBUG, Ops::tag) << Ops::name << " response status " << reply.first << ", not caching" << std::endl;
    }
}

// Local cache, else tree/storage; admits the result and wakes coalesced
// followers. Shared by every path RPC and by rpc_readfile_push.
template <typename Ops>
typename Ops::Reply resolve_path(const tl::request& req, const tl::engine& engine, const bool dest, const std::string& path_string) {
    LOG(DEBUG, Ops::tag) << "my address:" << static_cast<std::string>(engine.self()) << std::endl;
    LOG(DEBUG, Ops::tag) << "req_coming_from_addr: " << static_cast<std::string>(req.get_endpoint())
                         << ", path_string: " << path_string << std::endl;

    std::optional<CoalescedPath> coalesced;
    auto local = Ops::lookup_local(path_string, dest);
    Fetched<typename Ops::Reply> got = local ? std::move(*local) : fetch_from_tree<Ops>(engine, path_string, coalesced);
    Ops::note_reply(path_string, got.reply, got.source);
    const bool cached = got.source == Source::local_cache || got.source == Source::negative_ttl || got.source == Source::coalesced;
    admit_to_cache<Ops>(path_string, got.reply, cached);
    // Followers wake on complete() and read the cache: admit first.
    if(coalesced)
        coalesced->complete(got.reply.first);
    return std::move(got.reply);
}

template <typename Ops>
void serve_path_rpc(const tl::request& req, const tl::engine& engine, const bool dest, const std::string& path_string) {
    const typename Ops::Reply reply = resolve_path<Ops>(req, engine, dest, path_string);
    if constexpr(std::is_same_v<Ops, ReadOps>) {
        // An inline reply this large cannot be delivered (see RdmaRead::max_inline_bytes):
        // tell the child to read the file from the underlying filesystem instead.
        if(!dest && reply.second.size() > RdmaRead::max_inline_bytes) {
            LOG(WARNING, Ops::tag) << Ops::name << " for path " << path_string << ": " << reply.second.size()
                                   << " bytes is too large to reply inline, replying " << -EFBIG << std::endl;
            TIME_RPC(req.respond(typename Ops::Reply(-EFBIG, {})));
            return;
        }
    }
    if(!dest) {
        LOG(DEBUG, Ops::tag) << "payload size: " << reply.second.size() << std::endl;
        TIME_RPC(req.respond(reply));
    } else {
        LOG(DEBUG, Ops::tag) << "returning final response to client" << std::endl;
        TIME_RPC(req.respond(reply.first));
    }
}
} // namespace

void ServerLocalCacheProvider::rpcLstat(const tl::request& req, const bool dest, const std::string& path_string) const {
    serve_path_rpc<LstatOps>(req, get_engine(), dest, path_string);
}

void ServerLocalCacheProvider::rpcRead(const tl::request& req, const bool dest, const std::string& path_string) const {
    serve_path_rpc<ReadOps>(req, get_engine(), dest, path_string);
}

void ServerLocalCacheProvider::rpcReadPush(const tl::request& req,
const std::string& path_string,
tl::bulk& receiver,
const std::uint64_t capacity) const {
    const tl::engine& engine = get_engine();
    read_return_type fetched = resolve_path<ReadOps>(req, engine, false, path_string);
    std::string inline_reason;
    read_return_type reply = RdmaRead::deliver(engine, req.get_endpoint(), receiver, capacity, std::move(fetched),
                                               Constants::rdma_transfer_timeout_ms, inline_reason);
    if(!inline_reason.empty())
        LOG(WARNING, RPC_DATA_TAG) << "rpc_readfile_push for path " << path_string << ": " << inline_reason
                                   << "; replying inline" << std::endl;
    TIME_RPC(req.respond(reply));
}

void ServerLocalCacheProvider::rpcReaddir(const tl::request& req, const bool dest, const std::string& path_string) const {
    serve_path_rpc<ReaddirOps>(req, get_engine(), dest, path_string);
}
