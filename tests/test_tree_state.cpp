// Unit tests for src/copper/tree_state.h and src/copper/endpoint_cache.h
// (no network). Exit 0 = pass.
#include "copper/endpoint_cache.h"
#include "copper/tree_state.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

static int failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if(!(c)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                       \
        }                                                                     \
    } while(0)

using namespace CopperTree;

static std::vector<std::string> addrs(int n) {
    std::vector<std::string> v;
    for(int i = 0; i < n; ++i)
        v.push_back("a" + std::to_string(i));
    return v;
}

static void test_parent_failure_rebuilds() {
    // 7 nodes, 1 tree, k=2: a6 -> a2 -> a0.
    TreeState ts;
    ts.init(addrs(7), "a6", 1);
    auto s0 = ts.current();
    CHECK(s0->view.ancestors == (std::vector<std::string>{"a2", "a0"}));
    CHECK(s0->authoritative_root == false);
    // Parent a2 dies: members a0 a1 a3 a4 a5 a6 -> a6 at index 5, parent (5-1)/2=2 -> a3.
    CHECK(ts.mark_dead("a2"));
    auto s1 = ts.current();
    CHECK(s1->generation == s0->generation + 1);
    CHECK(*s1->view.parent() == "a3");
    CHECK(s1->view.root_addr() == "a0");
    CHECK(s1->local_dead == std::vector<std::string>{"a2"});
    // old snapshot untouched
    CHECK(*s0->view.parent() == "a2");
    // repeated / unknown / self marks are no-ops
    CHECK(!ts.mark_dead("a2"));
    CHECK(!ts.mark_dead("zz"));
    CHECK(!ts.mark_dead("a6"));
    CHECK(ts.current()->generation == s1->generation);
}

static void test_root_failure_promotes() {
    TreeState ts;
    ts.init(addrs(3), "a1", 1);
    CHECK(*ts.current()->view.parent() == "a0");
    CHECK(ts.mark_dead("a0"));
    auto s = ts.current();
    CHECK(s->view.is_root());      // a1 is the new segment root
    CHECK(!s->authoritative_root); // ...only because of a local mark
    TreeState t2;
    t2.init(addrs(3), "a2", 1);
    t2.mark_dead("a0");
    CHECK(*t2.current()->view.parent() == "a1"); // a2 now under a1
}

static void test_all_ancestors_dead() {
    TreeState ts;
    ts.init(addrs(2), "a1", 1);
    CHECK(ts.mark_dead("a0"));
    auto s = ts.current();
    CHECK(s->view.is_root());
    CHECK(s->view.members == std::vector<std::string>{"a1"});
}

static void test_multi_tree_shrinks() {
    // 4 trees, 4 nodes: everybody is a root; with a dead node, trees clamp.
    TreeState ts;
    ts.init(addrs(4), "a3", 4);
    CHECK(ts.current()->view.is_root());
    CHECK(ts.mark_dead("a0"));
    CHECK(ts.current()->view.is_root()); // 3 members, 3 trees
}

static void test_apply_epochs() {
    TreeState ts;
    ts.init(addrs(7), "a6", 1);
    ts.mark_dead("a2");
    // supervisor epoch 1 without a2 and a3: clears local marks
    auto members = without(addrs(7), {"a2", "a3"});
    CHECK(ts.apply(1, members) == TreeState::Apply::applied);
    auto s = ts.current();
    CHECK(s->epoch == 1);
    CHECK(s->local_dead.empty());
    // a6 at index 4 of [a0 a1 a4 a5 a6] -> parent (4-1)/2=1 -> a1
    CHECK(*s->view.parent() == "a1");
    CHECK(!s->authoritative_root);
    CHECK(ts.apply(1, members) == TreeState::Apply::stale);
    CHECK(ts.apply(0, members) == TreeState::Apply::stale);
    CHECK(ts.apply(2, {}) == TreeState::Apply::invalid);
    CHECK(ts.apply(3, {"a0", "a1"}) == TreeState::Apply::not_member);
    CHECK(!ts.current()->member);
    CHECK(ts.current()->view.is_root());
    // re-admitted later
    CHECK(ts.apply(4, addrs(7)) == TreeState::Apply::applied);
    CHECK(ts.current()->member);
    CHECK(*ts.current()->view.parent() == "a2");
}

// Property: under any sequence of local deaths, a node's parent always has a
// lower original rank, and the parent is never a dead node.
static void test_lower_rank_property() {
    const int n = 64;
    const auto all = addrs(n);
    unsigned seed = 12345;
    auto rnd = [&seed]() {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) & 0x7fff;
    };
    long views = 0;
    for(int trial = 0; trial < 200; ++trial) {
        const int me = 1 + static_cast<int>(rnd() % (n - 1));
        const int trees = 1 + static_cast<int>(rnd() % 4);
        TreeState ts;
        ts.init(all, all[me], trees);
        std::vector<std::string> dead;
        for(int step = 0; step < 20; ++step) {
            const int d = static_cast<int>(rnd() % n);
            if(d == me)
                continue;
            ts.mark_dead(all[d]);
            dead.push_back(all[d]);
            auto s = ts.current();
            ++views;
            int prev = me;
            for(const auto& a : s->view.ancestors) {
                const int r = std::stoi(a.substr(1));
                CHECK(r < prev);
                for(const auto& x : dead)
                    CHECK(x != a);
                prev = r;
            }
        }
    }
    std::printf("lower-rank property: %ld views checked\n", views);
}

static void test_concurrent_readers() {
    TreeState ts;
    ts.init(addrs(256), "a255", 2);
    std::atomic<bool> stop{false};
    std::atomic<long> reads{0};
    std::vector<std::thread> readers;
    for(int i = 0; i < 4; ++i)
        readers.emplace_back([&] {
            while(!stop.load()) {
                auto s = ts.current();
                if(!s->view.is_root())
                    CHECK(s->contains(*s->view.parent()));
                ++reads;
            }
        });
    for(int i = 0; i < 200; ++i)
        ts.mark_dead("a" + std::to_string(i));
    stop = true;
    for(auto& t : readers)
        t.join();
    CHECK(reads.load() > 0);
}

struct FakeEp {
    std::string addr;
    static inline std::atomic<int> alive{0};
    explicit FakeEp(std::string a) : addr(std::move(a)) {
        ++alive;
    }
    ~FakeEp() {
        --alive;
    }
};

static void test_endpoint_cache() {
    {
        EndpointCache<FakeEp> cache;
        int lookups = 0;
        auto lookup = [&lookups](const std::string& a) {
            ++lookups;
            return std::make_unique<FakeEp>(a);
        };
        cache.insert("p0", std::make_unique<FakeEp>("p0"));
        {
            EndpointCache<FakeEp>::Lease lease(cache);
            CHECK(lease.get("p0", lookup).addr == "p0");
            CHECK(lookups == 0);
            const FakeEp& e1 = lease.get("p1", lookup);
            CHECK(e1.addr == "p1");
            CHECK(&lease.get("p1", lookup) == &e1);
            CHECK(lookups == 1);
            CHECK(cache.users() == 1);
            bool threw = false;
            try {
                lease.get("bad", [](const std::string&) -> std::unique_ptr<FakeEp> { throw std::runtime_error("x"); });
            } catch(const std::runtime_error&) {
                threw = true;
            }
            CHECK(threw);
            CHECK(!cache.contains("bad"));
        }
        CHECK(cache.users() == 0);
        CHECK(cache.close(std::chrono::milliseconds(100)));
        CHECK(FakeEp::alive.load() == 0);
        bool refused = false;
        try {
            EndpointCache<FakeEp>::Lease late(cache);
        } catch(const std::runtime_error&) {
            refused = true;
        }
        CHECK(refused);
    }
    {
        // close() waits for a running lease, and leaks on timeout instead of freeing.
        EndpointCache<FakeEp> cache;
        cache.insert("p0", std::make_unique<FakeEp>("p0"));
        auto held = std::make_unique<EndpointCache<FakeEp>::Lease>(cache);
        const int before = FakeEp::alive.load();
        CHECK(!cache.close(std::chrono::milliseconds(50)));
        CHECK(FakeEp::alive.load() == before); // leaked, not freed
        held.reset();
    }
}

int main() {
    test_parent_failure_rebuilds();
    test_root_failure_promotes();
    test_all_ancestors_dead();
    test_multi_tree_shrinks();
    test_apply_epochs();
    test_lower_rank_property();
    test_concurrent_readers();
    test_endpoint_cache();
    if(failures) {
        std::fprintf(stderr, "test_tree_state: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_tree_state: PASS\n");
    return 0;
}
