#include "util.h"

#include "../startup/daemon_identity.h"
#include <filesystem>
#include <functional>
#include <mutex>
#include <sstream>
#include <unordered_map>

#include "../metric/ioctl_event.h"
#include "../metric/metrics.h"
#include "../metric/profiling.h"
#include "../startup/startup_tools.h"

std::string Util::rel_to_abs_path(const char* path) {
    if(!path) {
        LOG(FATAL) << "path was null" << std::endl;
        throw std::runtime_error("path was null");
    }

    if(strcmp(path, "/") == 0) {
        return Constants::target_path;
    }

    if(Constants::target_path == "/") {
        return std::string{path};
    }

    const auto suffix{path};
    const auto abs_path{Constants::target_path + suffix};

    return abs_path;
}

namespace {
// One command-line option: whether it takes a value and how to apply it.
struct OptionSpec {
    bool takes_value;
    std::function<void(const std::string&)> apply;
};

int positive(const std::string& v, const char* name) {
    return CopperStartup::parse_positive_timeout_ms(v, name);
}

void set_log_level(const std::string& v) {
    Constants::log_level = std::stoi(v);
    if(!Constants::is_valid_user_log_level(Constants::log_level))
        throw std::runtime_error("-log_level must be in range 0-5");
    Constants::startup_log_level = Constants::log_level;
    Constants::operation_log_level = Constants::log_level;
}

std::function<void(const std::string&)> set_bool01(const std::string& flag, bool& target) {
    return [flag, &target](const std::string& v) {
        if(v != "0" && v != "1")
            throw std::runtime_error(flag + " must be 0 or 1");
        target = v == "1";
    };
}

// Paths, network and logging.
void add_general_options(std::unordered_map<std::string, OptionSpec>& o) {
    o["--plus"] = {false, [](const std::string&) { Constants::fill_dir_plus = FUSE_FILL_DIR_PLUS; }};
    o["-tpath"] = {true, [](const std::string& v) { Constants::target_path = v; }};
    o["-vpath"] = {true, [](const std::string& v) { Constants::view_path = v; }};
    o["-trees"] = {true, [](const std::string& v) { Constants::trees = atoi(v.c_str()); }};
    o["-es"] = {true, [](const std::string& v) { Constants::es = std::stoi(v); }};
    o["-nf"] = {true, [](const std::string& v) { Constants::job_nodefile = v; }};
    o["-facility_address_book"] = {true, [](const std::string& v) { Constants::facility_address_book_path = v; }};
    o["-prefiltered_address_book"] = {
    true, [](const std::string& v) { Constants::prefiltered_address_book = std::stoi(v) != 0; }};
    o["-net_type"] = {true, [](const std::string& v) { Constants::network_type = v; }};
    o["-addr_write_sync_time"] = {true, [](const std::string& v) { Constants::address_write_sync_time = std::stoi(v); }};
    o["-log_level"] = {true, set_log_level};
    o["-startup_log_level"] = {
    true, [](const std::string& v) { Constants::startup_log_level = CopperStartup::parse_log_level(v, "startup"); }};
    o["-operation_log_level"] = {
    true, [](const std::string& v) { Constants::operation_log_level = CopperStartup::parse_log_level(v, "operation"); }};
    o["-log_type"] = {true, [](const std::string& v) { Constants::log_type = v; }};
    o["-log_output_dir"] = {true, [](const std::string& v) { Constants::log_output_dir = v; }};
}

// Caching and profiling.
void add_cache_and_profiling_options(std::unordered_map<std::string, OptionSpec>& o) {
    o["-max_cacheable_byte_size"] = {
    true, [](const std::string& v) { Constants::max_cacheable_byte_size = std::stoul(v); }};
    o["-rdma_threshold_bytes"] = {true, [](const std::string& v) { Constants::rdma_threshold_bytes = std::stoul(v); }};
    o["-rdma_transfer_timeout_ms"] = {
    true, [](const std::string& v) { Constants::rdma_transfer_timeout_ms = positive(v, "RDMA transfer"); }};
    o["-md_enoent_ttl_ms"] = {true, [](const std::string& v) { Constants::md_enoent_ttl_ms = std::stoi(v); }};
    o["-profile_metrics"] = {false, [](const std::string&) { Constants::profile_metrics = true; }};
    o["-profile_top_n"] = {true, [](const std::string& v) {
                               Constants::profile_metrics = true;
                               Constants::profile_top_n = std::stoi(v);
                           }};
    o["-profile_paths_full"] = {false, [](const std::string&) {
                                    Constants::profile_metrics = true;
                                    Constants::profile_paths_full = true;
                                }};
    o["-profile_snapshot_interval_s"] = {true, [](const std::string& v) {
                                             Constants::profile_metrics = true;
                                             Constants::profile_snapshot_interval_s = std::stoi(v);
                                         }};
}

// Startup, storage and tree-failover timeouts.
void add_timeout_and_failover_options(std::unordered_map<std::string, OptionSpec>& o) {
    o["-engine_startup_timeout_ms"] = {
    true, [](const std::string& v) { Constants::engine_startup_timeout_ms = positive(v, "engine startup"); }};
    o["-parent_ready_timeout_ms"] = {
    true, [](const std::string& v) { Constants::parent_ready_timeout_ms = positive(v, "parent readiness"); }};
    o["-storage_call_timeout_ms"] = {
    true, [](const std::string& v) { Constants::storage_call_timeout_ms = positive(v, "storage call"); }};
    o["-storage_offload_threads"] = {
    true, [](const std::string& v) { Constants::storage_offload_threads = positive(v, "storage offload threads"); }};
    o["-tree_rebuild"] = {true, set_bool01("-tree_rebuild", Constants::tree_rebuild)};
    o["-failover_direct_storage"] = {true, set_bool01("-failover_direct_storage", Constants::failover_direct_storage)};
    o["-forward_rpc_timeout_ms"] = {
    true, [](const std::string& v) { Constants::forward_rpc_timeout_ms = positive(v, "forward rpc"); }};
    o["-forward_stall_probe_ms"] = {
    true, [](const std::string& v) { Constants::forward_stall_probe_ms = positive(v, "forward stall probe"); }};
    o["-health_probe_timeout_ms"] = {
    true, [](const std::string& v) { Constants::health_probe_timeout_ms = positive(v, "health probe"); }};
    o["-health_check_interval_s"] = {true, [](const std::string& v) {
                                         Constants::health_check_interval_s = v == "0" ? 0 : positive(v, "health check interval");
                                     }};
    o["-health_fail_threshold"] = {
    true, [](const std::string& v) { Constants::health_fail_threshold = positive(v, "health fail threshold"); }};
}

const std::unordered_map<std::string, OptionSpec>& copper_options() {
    static const auto options = [] {
        std::unordered_map<std::string, OptionSpec> o;
        add_general_options(o);
        add_cache_and_profiling_options(o);
        add_timeout_and_failover_options(o);
        return o;
    }();
    return options;
}
} // namespace

// Consumes Copper's own options (setting Constants) and returns the rest,
// which are passed through to FUSE.
std::vector<std::string> Util::process_args(const int argc, char* argv[]) {
    umask(0);
    const std::vector<std::string> args(argv, argv + argc);
    const auto& options = copper_options();
    std::vector<std::string> passthrough;
    for(std::size_t i = 0; i < args.size(); ++i) {
        const auto it = options.find(args[i]);
        if(it == options.end()) {
            passthrough.push_back(args[i]);
            continue;
        }
        const OptionSpec& spec = it->second;
        if(!spec.takes_value) {
            spec.apply({});
            LOG(DEBUG) << args[i] << " was found" << std::endl;
            continue;
        }
        if(i + 1 >= args.size()) {
            LOG(FATAL) << Constants::usage << std::endl;
            throw std::runtime_error("no argument after " + args[i]);
        }
        spec.apply(args[i + 1]);
        LOG(DEBUG) << args[i] << " was found: " << args[i + 1] << std::endl;
        ++i;
    }

    if(!Constants::view_path.has_value()) {
        LOG(FATAL) << Constants::usage << std::endl;
        throw std::runtime_error("-vpath argument not found");
    }
    return passthrough;
}

std::vector<std::byte> Util::read_ent_file(const std::string& path) {
    // The descriptor is owned by `guard` from the moment open() succeeds, so it
    // is closed on every exit, including a throwing allocation of the result
    // vector (review r7 finding 3).
    struct FdGuard {
        int fd;
        ~FdGuard() {
            if(fd != -1) close(fd);
        }
    } guard{open(path.c_str(), O_RDONLY)};
    if(guard.fd == -1) {
        const int saved_errno = errno;
        LOG(WARNING) << "read file failed with errno: " << std::strerror(saved_errno) << std::endl;
        throw std::system_error(saved_errno, std::generic_category(), "failed to open file: " + path);
    }

    struct stat file_stat;
    if(fstat(guard.fd, &file_stat) == -1) {
        const int saved_errno = errno;
        LOG(WARNING) << "read file failed with errno: " << std::strerror(saved_errno) << std::endl;
        throw std::system_error(saved_errno, std::generic_category(), "failed to get file size for: " + path);
    }

    std::vector<std::byte> bytes(static_cast<std::size_t>(file_stat.st_size));

    // read() may return fewer bytes than requested; loop until EOF so a short
    // read never becomes a full-size result with a zero-filled tail. If the
    // file shrank after fstat, return only the bytes actually read.
    std::size_t total = 0;
    while(total < bytes.size()) {
        const ssize_t n = read(guard.fd, bytes.data() + total, bytes.size() - total);
        if(n == -1) {
            if(errno == EINTR) continue;
            const int saved_errno = errno;
            LOG(WARNING) << "read file failed with errno: " << std::strerror(saved_errno) << std::endl;
            throw std::system_error(saved_errno, std::generic_category(), "failed to read file: " + path);
        }
        if(n == 0) break;  // EOF earlier than fstat size: file was truncated concurrently
        total += static_cast<std::size_t>(n);
    }
    if(total != bytes.size()) {
        LOG(WARNING) << "file " << path << " changed size during read: fstat " << bytes.size() << " bytes, read "
                     << total << std::endl;
        bytes.resize(total);
    }
    return bytes;
}

std::optional<std::ofstream> Util::try_get_fstream_from_path(const char* path) {
    if(path == nullptr) {
        errno = EINVAL;
        LOG(ERROR) << "cstr path was null" << std::endl;
        return std::nullopt;
    }

    const std::string output_path_string = std::string(path);
    std::ofstream file(output_path_string, std::ios::out | std::ios::trunc);

    if(!file.is_open()) {
        const int saved_errno = errno;
        LOG(ERROR) << "failed to open path: " << output_path_string << std::endl;
        errno = saved_errno;
        return std::nullopt;
    }

    LOG(DEBUG) << "succesfully opened path: " << output_path_string << std::endl;

    return file;
}

#define GET_FS_STREAM(path_string, filename)                                         \
    if(fs_stream_opt) { fs_stream_opt->flush(); fs_stream_opt->close(); if(!*fs_stream_opt) throw std::runtime_error("metric report write failed"); } \
    output = (std::filesystem::path(Constants::tables_dir()) / Constants::profiling_final_subdir / filename).string(); \
    fs_stream_opt = Util::try_get_fstream_from_path(output.c_str());             \
    if(!fs_stream_opt.has_value()) {                                             \
        LOG(ERROR) << "failed to open fstream" << std::endl;                     \
        throw std::runtime_error("metric report open failed");                     \
    }

ReportResult Util::log_all_metrics(const std::string& path_string) {
    try {
    std::string output;
    std::optional<std::ofstream> fs_stream_opt = std::nullopt;
    std::filesystem::create_directories(std::filesystem::path(Constants::tables_dir()) / Constants::profiling_final_subdir);

    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_cache_tables_output_filename));
    fs_stream_opt.value() << CacheTables::tree_cache_table << std::endl;
    fs_stream_opt.value() << CacheTables::data_cache_table << std::endl;
    fs_stream_opt.value() << CacheTables::md_cache_table << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_operation_output_filename));
    fs_stream_opt.value() << Operations::log_operation << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_operation_time_output_filename));
    fs_stream_opt.value() << Operations::log_operation_time << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_cache_hit_output_filename));
    fs_stream_opt.value() << Operations::log_operation_cache_hit << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_cache_miss_output_filename));
    fs_stream_opt.value() << Operations::log_operation_cache_miss << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_data_cache_event_output_filename));
    fs_stream_opt.value() << CacheEvent::log_data_cache_event << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_tree_cache_event_output_filename));
    fs_stream_opt.value() << CacheEvent::log_tree_cache_event << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_md_cache_event_output_filename));
    fs_stream_opt.value() << CacheEvent::log_md_cache_event << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_operation_cache_neg_output_filename));
    fs_stream_opt.value() << Operations::log_operation_neg << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_ioctl_cache_event_output_filename));
    fs_stream_opt.value() << IoctlEvent::log_ioctl_event << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_data_cache_size_output_filename));
    fs_stream_opt.value() << DataCacheTable::get_data_size_metrics << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_tree_cache_size_output_filename));
    fs_stream_opt.value() << TreeCacheTable::get_data_size_metrics << std::endl;
    GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_md_cache_size_output_filename));
    fs_stream_opt.value() << MDCacheTable::get_data_size_metrics << std::endl;

    if(Profiling::enabled()) {
        GET_FS_STREAM(path_string, Constants::get_output_filename(Constants::log_md_ttl_event_output_filename));
        fs_stream_opt.value() << Profiling::log_md_ttl_event << std::endl;
    }
    fs_stream_opt->flush(); fs_stream_opt->close();
    if(!*fs_stream_opt) throw std::runtime_error("metric report write failed");
    return publish_cache_snapshot();
    } catch(const std::exception& error) { ReportResult result; result.error = error.what(); return result; }
}

namespace {
std::mutex cache_publication_mutex;
uint64_t cache_sequence = 0;
uint64_t cache_epoch = 0;
void durable_cache_file(const std::filesystem::path& path, const std::string& bytes) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if(fd < 0) throw std::system_error(errno, std::generic_category(), "create cache payload");
    struct Guard { int fd; ~Guard() { close(fd); } } guard{fd};
    size_t offset = 0;
    while(offset < bytes.size()) {
        auto count = write(fd, bytes.data() + offset, bytes.size() - offset);
        if(count < 0 && errno == EINTR) continue;
        if(count <= 0) throw std::system_error(errno ? errno : EIO, std::generic_category(), "write cache payload");
        offset += count;
    }
    if(fsync(fd) != 0) throw std::system_error(errno, std::generic_category(), "fsync cache payload");
}
void durable_cache_directory(const std::filesystem::path& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if(fd < 0) throw std::system_error(errno, std::generic_category(), "open cache directory");
    const int status = fsync(fd), saved = errno; close(fd);
    if(status != 0) throw std::system_error(saved, std::generic_category(), "fsync cache directory");
}
}

ReportResult Util::publish_cache_snapshot() {
    std::lock_guard<std::mutex> guard(cache_publication_mutex);
    ReportResult result;
    std::filesystem::path staging;
    try {
        const char* run = std::getenv("COPPER_RUN_ID");
        const char* generation = std::getenv("COPPER_DAEMON_GENERATION");
        if(!run || !*run || !generation || !*generation) throw std::runtime_error("cache snapshot requires COPPER_RUN_ID and COPPER_DAEMON_GENERATION");
        const auto root = std::filesystem::path(Constants::tables_dir()) / "cache-snapshots";
        std::filesystem::create_directories(root);
        std::string pattern = (root / ".pending-XXXXXXXX").string();
        std::vector<char> temporary(pattern.begin(), pattern.end()); temporary.push_back('\0');
        const char* created = mkdtemp(temporary.data());
        if(!created) throw std::system_error(errno, std::generic_category(), "create cache generation");
        staging = created;
        const auto sequence = ++cache_sequence;
        // Each formatter takes its table's own lock/copy. This is per-table
        // occupancy capture, NOT a simultaneous multi-cache or cluster snapshot.
        std::ostringstream data, tree, metadata;
        DataCacheTable::get_data_size_metrics(data);
        TreeCacheTable::get_data_size_metrics(tree);
        MDCacheTable::get_data_size_metrics(metadata);
        const std::vector<std::pair<std::string, std::string>> tables = {
            {"data", data.str()}, {"tree", tree.str()}, {"metadata", metadata.str()}};
        std::ostringstream manifest;
        manifest << "{\"schema_version\":1,\"run_id\":" << CopperStartup::identity_json_string(run)
                 << ",\"daemon_generation\":" << CopperStartup::identity_json_string(generation)
                 << ",\"host\":" << CopperStartup::identity_json_string(Constants::my_hostname)
                 << ",\"epoch\":" << cache_epoch << ",\"sequence\":" << sequence
                 << ",\"capture_semantics\":\"per-table-locked-copy\",\"tables\":{";
        bool first = true;
        for(const auto& table : tables) {
            const auto filename = table.first + ".output";
            durable_cache_file(staging / filename, table.second);
            if(!first) manifest << ',';
            first = false;
            manifest << CopperStartup::identity_json_string(table.first) << ":{\"path\":"
                     << CopperStartup::identity_json_string(filename) << ",\"sha256\":"
                     << CopperStartup::identity_json_string(profiler_sha256(table.second)) << '}';
        }
        manifest << "}}\n";
        durable_cache_file(staging / "cache_snapshot.json.pending", manifest.str());
        durable_cache_directory(staging);
        const auto final = root / ("snapshot-" + staging.filename().string().substr(9));
        std::filesystem::rename(staging, final);
        staging.clear();
        // The consumer recursively searches for cache_snapshot.json; keep the
        // commit name invisible even while it traverses a staging directory.
        std::filesystem::rename(final / "cache_snapshot.json.pending", final / "cache_snapshot.json");
        durable_cache_directory(final);
        durable_cache_directory(root);
        result.success = true; result.manifest_path = (final / "cache_snapshot.json").string();
        for(const auto& table : tables) result.files.push_back((final / (table.first + ".output")).string());
    } catch(const std::exception& error) {
        result.error = error.what();
        if(!staging.empty()) { std::error_code ignored; std::filesystem::remove_all(staging, ignored); }
    }
    return result;
}

ReportResult Util::log_profiling_metrics(const std::string& path_string, const std::string& snapshot_tag) {
    ReportResult cache; cache.success = true;
    if(snapshot_tag.empty()) { cache = publish_cache_snapshot(); if(!cache.success) return cache; }
    if(!Profiling::enabled()) return cache;
    return Profiling::write_reports(path_string, snapshot_tag);
}

void Util::clear_cache_tables() {
    CacheTables::data_cache_table.clear();
    CacheTables::md_cache_table.clear();
    CacheTables::tree_cache_table.clear();
}

ReportResult Util::reset_fs() {
    clear_cache_tables();

    IoctlEvent::reset_ioctl_event();
    const auto report = Profiling::reset();
    if(!report.success) {
        LOG(ERROR) << "failed to publish closing profiling interval: " << report.error << std::endl;
    }
    return report;
}

bool Util::is_recursive_path_string(const std::string& path_string) {
    if(!Constants::view_path.has_value()) {
        throw std::runtime_error("view_path was std::nullopt!");
    }

    const auto& view_path_value = Constants::view_path.value();
    auto res = std::mismatch(view_path_value.begin(), view_path_value.end(), path_string.begin());

    return res.first == view_path_value.end();
}
