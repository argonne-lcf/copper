#ifndef COPPER_CXI_ADDRESS_H
#define COPPER_CXI_ADDRESS_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// CXI engine addresses look like "ofi+cxi://0x093f0400": the NIC address in
// the high bits and the endpoint index (libfabric PID) in the low 9 bits. The
// address book lists every node at endpoint 0. A daemon that comes up on the
// right NIC but a different endpoint (another process already held endpoint
// 0 on that NIC) is still not in the address book; this explains why.
namespace CxiAddress {

constexpr unsigned endpoint_bits = 9;
constexpr std::uint32_t endpoint_mask = (1u << endpoint_bits) - 1;

struct Parsed {
    std::uint32_t nic;
    std::uint32_t endpoint;
};

inline std::optional<Parsed> parse(const std::string& addr) {
    static const std::string prefix = "ofi+cxi://0x";
    if(addr.compare(0, prefix.size(), prefix) != 0 || addr.size() == prefix.size() || addr.size() > prefix.size() + 8)
        return std::nullopt;
    std::uint32_t value = 0;
    for(std::size_t i = prefix.size(); i < addr.size(); ++i) {
        const char c = addr[i];
        unsigned digit;
        if(c >= '0' && c <= '9')
            digit = static_cast<unsigned>(c - '0');
        else if(c >= 'a' && c <= 'f')
            digit = static_cast<unsigned>(c - 'a' + 10);
        else if(c >= 'A' && c <= 'F')
            digit = static_cast<unsigned>(c - 'A' + 10);
        else
            return std::nullopt;
        value = (value << 4) | digit;
    }
    return Parsed{value >> endpoint_bits, value & endpoint_mask};
}

// Why my_addr is missing from the address book, for the startup error.
inline std::string explain_not_in_book(const std::string& my_addr, const std::vector<std::string>& book) {
    const std::string head = "engine address " + my_addr + " is not in the address book; ";
    const auto mine = parse(my_addr);
    if(mine) {
        for(const auto& entry : book) {
            const auto other = parse(entry);
            if(other && other->nic == mine->nic && other->endpoint != mine->endpoint)
                return head + "same NIC as address-book entry " + entry + " but endpoint " +
                std::to_string(mine->endpoint) + " instead of " + std::to_string(other->endpoint) +
                ": another process held that endpoint on this NIC when the daemon started "
                "(check for a leftover cu_fuse or another libfabric/CXI program on the node)";
        }
    }
    return head + "the endpoint NIC does not match the address-book column (pin -net_type to cxi://cxiN)";
}

} // namespace CxiAddress

#endif // COPPER_CXI_ADDRESS_H
