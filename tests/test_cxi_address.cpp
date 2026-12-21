// CxiAddress::explain_not_in_book: the startup error when the engine address
// is missing from the address book. Job 9242604: 10 daemons came up on the
// right NIC but endpoint 1 (0x...01 instead of 0x...00) while a probe held
// endpoint 0; the old message blamed the NIC and suggested -net_type, which
// was wrong.
#include "copper/cxi_address.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(expr) do { if(!(expr)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while(0)

static bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

int main() {
    // parse: NIC in the high bits, endpoint in the low 9
    auto p = CxiAddress::parse("ofi+cxi://0x093f0401");
    CHECK(p && p->nic == (0x093f0401u >> 9) && p->endpoint == 1);
    auto q = CxiAddress::parse("ofi+cxi://0x093f0400");
    CHECK(q && q->nic == p->nic && q->endpoint == 0);
    CHECK(CxiAddress::parse("ofi+cxi://0x093F0400")->nic == q->nic);
    CHECK(!CxiAddress::parse("ofi+tcp://10.0.0.1:1234"));
    CHECK(!CxiAddress::parse("ofi+cxi://0x"));
    CHECK(!CxiAddress::parse("ofi+cxi://0x12g4"));
    CHECK(!CxiAddress::parse("ofi+cxi://0x1234567890"));
    // a different NIC, endpoint 0: bit 9 set => different NIC
    CHECK(CxiAddress::parse("ofi+cxi://0x093f0600")->nic != q->nic);

    const std::vector<std::string> book = {"ofi+cxi://0x05ed6600", "ofi+cxi://0x093f0400", "ofi+cxi://0x0a252000"};

    // same NIC, other endpoint: names the endpoint, not the NIC
    const std::string slot = CxiAddress::explain_not_in_book("ofi+cxi://0x093f0401", book);
    std::printf("slot case: %s\n", slot.c_str());
    CHECK(has(slot, "engine address ofi+cxi://0x093f0401 is not in the address book"));
    CHECK(has(slot, "same NIC as address-book entry ofi+cxi://0x093f0400"));
    CHECK(has(slot, "endpoint 1 instead of 0"));
    CHECK(!has(slot, "-net_type"));

    // genuinely other NIC (e.g. came up on cxi1): keeps the -net_type advice
    const std::string nic = CxiAddress::explain_not_in_book("ofi+cxi://0x0b000000", book);
    std::printf("nic case: %s\n", nic.c_str());
    CHECK(has(nic, "the endpoint NIC does not match"));
    CHECK(has(nic, "-net_type"));
    CHECK(!has(nic, "same NIC"));

    // non-CXI address: generic message, no crash
    const std::string tcp = CxiAddress::explain_not_in_book("ofi+tcp://10.0.0.1:1", book);
    CHECK(has(tcp, "is not in the address book"));
    CHECK(!has(tcp, "same NIC"));

    std::printf("PASS: cxi address explanation\n");
    return 0;
}
