// Util::process_args: Copper options are consumed and applied to Constants,
// everything else passes through to FUSE in order, and malformed options fail
// with the documented messages.
#include "fs/util.h"
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

#define CHECK(expr)                                                                       \
    do {                                                                                  \
        if(!(expr)) {                                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while(0)

static std::vector<std::string> run(std::vector<std::string> args) {
    std::vector<char*> argv;
    for(auto& a : args)
        argv.push_back(a.data());
    return Util::process_args(static_cast<int>(argv.size()), argv.data());
}

static std::string error_of(std::vector<std::string> args) {
    try {
        run(std::move(args));
    } catch(const std::exception& ex) {
        return ex.what();
    }
    return "";
}

int main() {
    const auto rest = run({"cu_fuse", "-f", "-tpath", "/lus", "-vpath", "/tmp/view", "-trees", "3", "-es", "4", "--plus",
    "-log_level", "2", "-tree_rebuild", "0", "-failover_direct_storage", "0", "-health_check_interval_s", "0", "-forward_rpc_timeout_ms",
    "777", "-profile_top_n", "9", "-prefiltered_address_book", "1", "-nf", "/nodes", "-s", "/mnt/copper"});
    CHECK((rest == std::vector<std::string>{"cu_fuse", "-f", "-s", "/mnt/copper"}));
    CHECK(Constants::target_path == "/lus");
    CHECK(Constants::max_cacheable_byte_size == ULONG_MAX);  // default: no cache limit
    CHECK(Constants::rdma_threshold_bytes == 4096 && Constants::rdma_transfer_timeout_ms == 60000);
    CHECK(Constants::view_path && *Constants::view_path == "/tmp/view");
    CHECK(Constants::trees == 3 && Constants::es == 4);
    CHECK(Constants::fill_dir_plus.has_value());
    CHECK(Constants::log_level == 2 && Constants::startup_log_level == 2 && Constants::operation_log_level == 2);
    CHECK(!Constants::tree_rebuild && !Constants::failover_direct_storage);
    CHECK(Constants::health_check_interval_s == 0);
    CHECK(Constants::forward_rpc_timeout_ms == 777);
    CHECK(Constants::profile_metrics && Constants::profile_top_n == 9);
    CHECK(Constants::prefiltered_address_book);
    CHECK(Constants::job_nodefile && *Constants::job_nodefile == "/nodes");

    // Later per-category levels override -log_level.
    run({"cu_fuse", "-vpath", "/v", "-log_level", "1", "-startup_log_level", "4"});
    CHECK(Constants::operation_log_level == 1 && Constants::startup_log_level == 4);

    run({"cu_fuse", "-vpath", "/v", "-rdma_threshold_bytes", "0", "-rdma_transfer_timeout_ms", "500", "-max_cacheable_byte_size", "99"});
    CHECK(Constants::rdma_threshold_bytes == 0 && Constants::rdma_transfer_timeout_ms == 500);
    CHECK(Constants::max_cacheable_byte_size == 99);
    CHECK(!error_of({"cu_fuse", "-vpath", "/v", "-rdma_transfer_timeout_ms", "0"}).empty());
    CHECK(error_of({"cu_fuse", "-vpath"}) == "no argument after -vpath");
    CHECK(error_of({"cu_fuse", "-vpath", "/v", "-tree_rebuild", "2"}) == "-tree_rebuild must be 0 or 1");
    CHECK(error_of({"cu_fuse", "-vpath", "/v", "-log_level", "9"}) == "-log_level must be in range 0-5");
    CHECK(!error_of({"cu_fuse", "-vpath", "/v", "-forward_rpc_timeout_ms", "0"}).empty());
    Constants::view_path.reset();
    CHECK(error_of({"cu_fuse", "-tpath", "/x"}) == "-vpath argument not found");
    std::puts("PASS process_args");
    return 0;
}
