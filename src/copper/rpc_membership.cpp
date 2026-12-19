// cu_fuse_membership: push a membership epoch to the local cu_fuse daemon.
//
// Used by the launcher when some daemons never became ready at startup: the
// survivors are told the new member list (the startup address book with the
// dead hosts removed, original order kept) so every daemon rebuilds the same
// tree at once, instead of each child discovering its dead startup parent on
// its first forward (which waits out -parent_ready_timeout_ms).
//
//   cu_fuse_membership <network-type> <provider-id> <member-address-book> <hostname> <epoch>
//
// <member-address-book> holds "host address" rows of the surviving members in
// startup order; <hostname> must be one of them (the daemon to update).
// Prints one line "COPPER_MEMBERSHIP_<OK|FAIL> status=<n> <description>" and
// exits 0 only when the daemon applied the epoch (or already had it).
#include <thallium.hpp>
#include <thallium/serialization/stl/pair.hpp>
#include <thallium/serialization/stl/string.hpp>
#include <thallium/serialization/stl/vector.hpp>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tl = thallium;

namespace {
constexpr int kUsageError = 2;

std::optional<unsigned long long> parse_unsigned(const char* text) {
    char* end = nullptr;
    errno = 0;
    const auto value = std::strtoull(text, &end, 10);
    if(errno != 0 || end == text || *end != '\0')
        return std::nullopt;
    return value;
}

struct MemberBook {
    std::vector<std::string> members; // addresses in startup order
    std::string target_address;       // address of the requested host ("" if absent)
};

MemberBook read_member_book(std::istream& input, const std::string& requested_host) {
    MemberBook book;
    std::string hostname, address;
    while(input >> hostname >> address) {
        const auto dot = hostname.find('.');
        if(dot != std::string::npos)
            hostname.resize(dot);
        book.members.push_back(address);
        if(hostname == requested_host)
            book.target_address = address;
    }
    return book;
}

std::pair<int, std::string> push_epoch(const std::string& network_type,
const uint16_t provider,
const std::string& address,
const std::uint64_t epoch,
const std::vector<std::string>& members) {
    auto engine = tl::engine{network_type, THALLIUM_SERVER_MODE};
    std::pair<int, std::string> reply{-1, ""};
    {
        auto endpoint = engine.lookup(address);
        tl::provider_handle handle(endpoint, provider);
        auto rpc = engine.define("rpc_membership_update");
        reply = rpc.on(handle).timed(std::chrono::seconds(30), epoch, members);
    }
    engine.finalize();
    return reply;
}
struct Args {
    std::string network_type;
    uint16_t provider = 0;
    std::uint64_t epoch = 0;
    std::string book_path;
    std::string host;
};

// Validates argv; prints the reason and returns nullopt on a usage error.
std::optional<Args> parse_args(const int argc, char** argv) {
    if(argc != 6) {
        std::cerr
        << "usage: cu_fuse_membership <network-type> <provider-id> <member-address-book> <hostname> <epoch>\n";
        return std::nullopt;
    }
    const auto provider = parse_unsigned(argv[2]);
    if(!provider || *provider > UINT16_MAX) {
        std::cerr << "invalid provider id: " << argv[2] << '\n';
        return std::nullopt;
    }
    const auto epoch = parse_unsigned(argv[5]);
    if(!epoch || *epoch == 0) {
        std::cerr << "epoch must be a positive integer: " << argv[5] << '\n';
        return std::nullopt;
    }
    return Args{argv[1], static_cast<uint16_t>(*provider), static_cast<std::uint64_t>(*epoch), argv[3], argv[4]};
}

// 0 applied; 1 stale = this epoch (or newer) is already in place, which is
// what a retried push looks like.
int report_push(const Args& args, const MemberBook& book) {
    try {
        const auto [status, description] =
        push_epoch(args.network_type, args.provider, book.target_address, args.epoch, book.members);
        const bool ok = status == 0 || status == 1;
        std::cout << (ok ? "COPPER_MEMBERSHIP_OK" : "COPPER_MEMBERSHIP_FAIL") << " status=" << status
                  << " members=" << book.members.size() << " " << description << '\n';
        return ok ? 0 : 1;
    } catch(const std::exception& error) {
        std::cout << "COPPER_MEMBERSHIP_FAIL status=-1 " << error.what() << '\n';
        return 1;
    }
}
} // namespace

int main(int argc, char** argv) {
    const auto args = parse_args(argc, argv);
    if(!args)
        return kUsageError;
    std::ifstream input(args->book_path);
    if(!input) {
        std::cerr << "failed to open member address book: " << args->book_path << '\n';
        return kUsageError;
    }
    const MemberBook book = read_member_book(input, args->host);
    if(book.members.empty() || book.target_address.empty()) {
        std::cout << "COPPER_MEMBERSHIP_FAIL status=-2 host " << args->host << " absent from member address book\n";
        return 1;
    }
    return report_push(*args, book);
}
