#ifndef SERVER_LOCAL_CACHE_PROVIDER_H
#define SERVER_LOCAL_CACHE_PROVIDER_H

#include "../cache/abt_sync.h"
#include "../cache/parent_readiness.h"
#include "byte_vector_serialization.h" // bulk std::vector<std::byte> (wire-identical)
#include "endpoint_cache.h"
#include "leased_ptr.h"
#include "tree_state.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thallium.hpp>
#include <thallium/serialization/stl/pair.hpp>
#include <thallium/serialization/stl/string.hpp>
#include <thallium/serialization/stl/vector.hpp>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "../aixlog.h"
#include "../cache/cache_tables.h"
#include "../fs/util.h"
#include "node_tree.h"

#define RPC_METADATA_TAG "rpc_getattr"
#define RPC_DATA_TAG "rpc_readfile"
#define RPC_READDIR_TAG "rpc_readdir"
#define RPC_TAG "rpc"

#define START_RPC_TIMER(thread_location)                                                                                         \
    LOG(TRACE, RPC_TAG) << __FUNCTION__ << " " << thread_location << " rpc timer for path_string: " << path_string << std::endl; \
    LOG(TRACE, RPC_TAG) << __FUNCTION__ << " " << thread_location << " starting rpc timer" << std::endl;                         \
    auto rpc_start = std::chrono::high_resolution_clock::now();

#define STOP_RPC_TIMER(thread_location)                                                                                              \
    {                                                                                                                                \
        LOG(TRACE, RPC_TAG) << __FUNCTION__ << " " << thread_location << " stopping rpc timer" << std::endl;                         \
        auto rpc_end = std::chrono::high_resolution_clock::now();                                                                    \
        std::chrono::duration<double, std::milli> rpc_diff = rpc_end - rpc_start;                                                    \
        LOG(TRACE, RPC_TAG) << __FUNCTION__ << " " thread_location << " total rpc time: " << rpc_diff.count() << " ms" << std::endl; \
    }

#define TIME_RPC(expression)         \
    START_RPC_TIMER("copper thread") \
    expression;                      \
    STOP_RPC_TIMER("copper thread")

#define TIME_RPC_FUSE_THREAD(expression) \
    START_RPC_TIMER("cu_fuse thread")    \
    expression;                          \
    STOP_RPC_TIMER("cu_fuse thread")

namespace tl = thallium;

class ServerLocalCacheProvider : public tl::provider<ServerLocalCacheProvider> {
    public:
    static inline std::vector<std::pair<std::string, std::string>> global_peer_pairs;
    static inline std::vector<std::string> node_address_data;
    static constexpr uint16_t provider_id = 0;

    static inline tl::remote_procedure rpc_lstat;
    static inline tl::remote_procedure rpc_readfile;
    // Forwarded reads at or above -rdma_threshold_bytes: the parent pushes the
    // bytes into the child's exposed buffer (copper/rdma_read.h).
    static inline tl::remote_procedure rpc_readfile_push;
    static inline tl::remote_procedure rpc_readdir;
    static inline tl::remote_procedure rpc_is_ready;
    static inline std::atomic<tl::engine*> my_engine{nullptr};
    // Parent/child startup races at scale can lead to HG_NOENTRY if a child
    // forwards an RPC before the parent provider has completed registration.
    // This local flag is exposed through a tiny readiness RPC so children can
    // wait for an actual ready parent instead of relying only on global sleep.
    static inline std::atomic<bool> provider_ready{false};
    static inline std::atomic<long long> provider_ready_after_us{-1};
    static inline std::chrono::steady_clock::time_point provider_start_time;
    // Readiness flag + Argobots mutex + shared-failure stamp for the parent
    // readiness wait (see cache/parent_readiness.h).
    static inline ParentReadiness::Gate parent_provider_ready_gate;
    // Parent endpoint, resolved once in start_thallium_engine() under the
    // startup watchdog, before the provider is published. RPC handlers copy it
    // instead of calling the untimed tl::engine::lookup on every request.
    // Reset in cu_fuse_destroy before engine finalize.
    // Parent endpoint resolved once at startup. Handlers borrow it through a
    // counted lease; cu_fuse_destroy closes it (bounded wait, never frees under
    // a running handler). Review r4 finding 2.
    // Endpoints of tree peers (startup parent pre-resolved; parents chosen by a
    // rebuilt view are resolved on first use). Closed in cu_fuse_destroy.
    static inline EndpointCache<tl::endpoint> peer_endpoints;
    // Address of the parent chosen at startup: only it goes through the
    // startup readiness gate (parent_provider_ready_gate).
    static inline std::string startup_parent_addr;
    // Swappable overlay tree (rebuilt on node failure / membership epochs).
    static inline CopperTree::TreeState tree_state;
    static inline tl::remote_procedure rpc_membership_update;
    // Failures detected by this daemon, drained by the health thread into
    // ${logs_dir}/membership/reports/ (handlers never write files).
    struct FailureReport {
        std::string failed_addr;
        std::string reason;
        std::string detected_by; // "forward" | "health_check"
        long long detected_at_ms;
        std::uint64_t generation;
        std::string new_parent; // "" when this node is now a root
    };
    static inline std::mutex failure_reports_mtx;
    static inline std::vector<FailureReport> failure_reports;
    static inline std::atomic<bool> health_stop{false};
    static inline std::atomic<long> health_checks{0};
    static inline std::mutex health_misses_mtx;
    static inline std::unordered_map<std::string, int> health_misses;
    // One sweep over the current ancestors (called from the health ULT).
    static void health_check_ancestors(const tl::engine& engine);
    static inline std::atomic<long> failovers{0};
    static inline std::atomic<long> direct_storage_fallbacks{0};
    static inline std::atomic<long long> first_successful_parent_rpc_after_us{-1};
    // Short-lived exact-path ENOENT cache used to collapse repeated metadata
    // probes without treating whole parent directories as missing.
    static inline std::unordered_map<std::string, std::chrono::steady_clock::time_point> md_enoent_ttl_cache;
    static inline std::mutex md_enoent_ttl_cache_mtx;

    ServerLocalCacheProvider(const tl::engine& serverEngine, const std::vector<std::string>& addresses)
    : tl::provider<ServerLocalCacheProvider>{serverEngine, provider_id} {
        define("rpc_lstat", &ServerLocalCacheProvider::rpcLstat);
        define("rpc_readfile", &ServerLocalCacheProvider::rpcRead);
        define("rpc_readfile_push", &ServerLocalCacheProvider::rpcReadPush);
        define("rpc_readdir", &ServerLocalCacheProvider::rpcReaddir);
        define("rpc_is_ready", &ServerLocalCacheProvider::rpcIsReady);
        define("rpc_membership_update", &ServerLocalCacheProvider::rpcMembershipUpdate);

        get_engine().push_finalize_callback([this]() { delete this; });
    }

    using lstat_return_type = std::pair<int, std::vector<std::byte>>;
    using lstat_final_return_type = int;
    void rpcLstat(const tl::request& req, bool dest, const std::string& path_string) const;

    using read_return_type = std::pair<ssize_t, std::vector<std::byte>>;
    using read_final_return_type = ssize_t;
    void rpcRead(const tl::request& req, bool dest, const std::string& path_string) const;
    // Replies read_return_type; an empty payload with size >= 0 means the
    // bytes were written into `receiver` (see RdmaRead::deliver).
    void rpcReadPush(const tl::request& req, const std::string& path_string, tl::bulk& receiver, std::uint64_t capacity) const;

    using readdir_return_type = std::pair<int, std::vector<std::string>>;
    using readdir_final_return_type = int;
    void rpcReaddir(const tl::request& req, bool dest, const std::string& path_string) const;

    void rpcIsReady(const tl::request& req) const;

    // Supervisor push: (epoch, member addresses in original order). Replies
    // (status, description): 0 applied, 1 stale epoch (no change), 2 this node
    // is not a member, -EINVAL invalid list. epoch 0 = query only.
    using membership_return_type = std::pair<int, std::string>;
    void rpcMembershipUpdate(const tl::request& req, std::uint64_t epoch, const std::vector<std::string>& members) const;

    // Marks `addr` dead in the local view, records a report and logs the node
    // failure. Returns true if the view changed.
    static bool report_node_failure(const std::string& addr, const std::string& reason, const char* detected_by);
    static std::string host_of(const std::string& addr);
    static std::string describe(const CopperTree::Snapshot& snap);

    ServerLocalCacheProvider(const ServerLocalCacheProvider&) = delete;
    ServerLocalCacheProvider(ServerLocalCacheProvider&&) = delete;
    ServerLocalCacheProvider& operator=(const ServerLocalCacheProvider&) = delete;
    ServerLocalCacheProvider& operator=(ServerLocalCacheProvider&&) = delete;
};

#endif // SERVER_LOCAL_CACHE_PROVIDER_H
