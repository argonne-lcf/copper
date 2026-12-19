// Tree rebuild core (tree_view.h):
//  A. build_view gives the same parent/ancestors as the startup path
//     (NodeTree::get_my_tree_segment + build_my_tree) for N=1..2048, T=1..16.
//  B. Lower-rank-parent property: for random failure sets, every parent has a
//     smaller ORIGINAL rank than its child, in every epoch.
//  C. Mixed epochs cannot loop: following "parent in whatever epoch that node
//     is on" always reaches a root in at most N hops.
//  D. A removed node cannot build a view; segment count > members rejected.
#include "copper/node_tree.h"
#include "copper/tree_view.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <unordered_map>

#define CHECK(e)                                                                       \
    do {                                                                               \
        if(!(e)) {                                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #e); \
            std::exit(1);                                                              \
        }                                                                              \
    } while(0)

using namespace CopperTree;

static std::vector<std::string> addrs(int n) {
    std::vector<std::string> v;
    for(int i = 0; i < n; ++i)
        v.push_back("ofi+cxi://0x" + std::to_string(1000 + i));
    return v;
}

static void free_tree(Node* n) {
    if(!n)
        return;
    for(Node* c : n->children)
        free_tree(c);
    delete n;
}

// Ancestor chain of every member according to the legacy startup builder.
static std::unordered_map<std::string, std::vector<std::string>> legacy_chains(const std::vector<std::string>& all, int trees) {
    std::unordered_map<std::string, std::vector<std::string>> out;
    std::vector<std::string> copy = all;
    std::vector<std::string> done;
    for(const auto& a : all) {
        if(out.count(a))
            continue;
        std::string me = a;
        auto seg = NodeTree::get_my_tree_segment(copy, me, trees);
        Node* root = NodeTree::build_my_tree(nullptr, seg);
        std::function<void(const Node*)> walk = [&](const Node* n) {
            std::vector<std::string> chain;
            for(const Node* p = n->parent; p; p = p->parent)
                chain.push_back(p->addr);
            out[n->addr] = chain;
            for(const Node* c : n->children)
                walk(c);
        };
        walk(root);
        free_tree(root);
    }
    return out;
}

int main() {
    // A: equivalence with the startup builder (all N, T; every node for small N, sampled above).
    long checked = 0;
    for(int n = 1; n <= 2048; n = n < 160 ? n + 1 : n + 37) {
        auto all = addrs(n);
        for(int t = 1; t <= 16 && t <= n; ++t) {
            auto legacy = legacy_chains(all, t);
            CHECK(legacy.size() == static_cast<std::size_t>(n));
            const int stride = n <= 160 ? 1 : 13;
            for(int i = 0; i < n; i += stride) {
                auto v = build_view(all, all[i], t, 0);
                CHECK(v.ancestors == legacy[all[i]]);
                ++checked;
            }
        }
    }
    { // the exact edges: 2048 and the fanout thresholds
        for(int n : {31, 32, 121, 122, 341, 342, 781, 782, 1555, 1556, 2048}) {
            auto all = addrs(n);
            for(int t : {1, 2, 3, 16}) {
                auto legacy = legacy_chains(all, t);
                for(int i = 0; i < n; ++i)
                    CHECK(build_view(all, all[i], t, 0).ancestors == legacy[all[i]]);
                checked += n;
            }
        }
    }
    std::printf("A ok: %ld views equal the startup builder\n", checked);

    // B + C: random failures, lower-rank parent, no loops across mixed epochs.
    std::mt19937 rng(12345);
    long props = 0;
    for(int trial = 0; trial < 400; ++trial) {
        const int n = 1 + static_cast<int>(rng() % 2048);
        const int t = 1 + static_cast<int>(rng() % std::min(16, n));
        auto all = addrs(n);
        std::unordered_map<std::string, int> rank;
        for(int i = 0; i < n; ++i)
            rank[all[i]] = i;
        // epoch chain: 0 = all, then remove a few nodes per epoch
        std::vector<std::vector<std::string>> epochs{all};
        for(int e = 1; e <= 3; ++e) {
            std::vector<std::string> failed;
            const int kill = static_cast<int>(rng() % std::max(1, n / 20 + 1));
            for(int k = 0; k < kill; ++k)
                failed.push_back(epochs.back()[rng() % epochs.back().size()]);
            auto next = without(epochs.back(), failed);
            if(static_cast<int>(next.size()) < t)
                break;
            epochs.push_back(next);
        }
        std::vector<std::unordered_map<std::string, std::string>> parent_in(epochs.size());
        for(std::size_t e = 0; e < epochs.size(); ++e) {
            for(const auto& a : epochs[e]) {
                auto v = build_view(epochs[e], a, t, e);
                if(v.parent()) {
                    CHECK(rank.at(*v.parent()) < rank.at(a));
                    for(std::size_t j = 1; j < v.ancestors.size(); ++j)
                        CHECK(rank.at(v.ancestors[j]) < rank.at(v.ancestors[j - 1]));
                    parent_in[e][a] = *v.parent();
                }
                ++props;
            }
        }
        // C: each node picks a random epoch it belongs to; walk must end.
        for(int walk = 0; walk < 20; ++walk) {
            std::string cur = epochs.back()[rng() % epochs.back().size()];
            int hops = 0;
            while(true) {
                std::vector<std::size_t> mine;
                for(std::size_t e = 0; e < epochs.size(); ++e)
                    if(std::find(epochs[e].begin(), epochs[e].end(), cur) != epochs[e].end())
                        mine.push_back(e);
                if(mine.empty())
                    break; // forwarded to a dead node: caller retries, still no loop
                const std::size_t e = mine[rng() % mine.size()];
                auto it = parent_in[e].find(cur);
                if(it == parent_in[e].end())
                    break; // root in its epoch
                cur = it->second;
                CHECK(++hops <= n);
            }
        }
    }
    std::printf("B/C ok: %ld views, parent rank always lower, mixed-epoch walks terminate\n", props);

    // D
    {
        auto all = addrs(10);
        auto alive = without(all, {all[3]});
        bool threw = false;
        try {
            build_view(alive, all[3], 2, 1);
        } catch(const std::invalid_argument&) {
            threw = true;
        }
        CHECK(threw);
        threw = false;
        try {
            build_view(addrs(2), addrs(2)[0], 3, 0);
        } catch(const std::invalid_argument&) {
            threw = true;
        }
        CHECK(threw);
        // a dead root: the next lowest rank of that segment becomes root
        auto v = build_view(without(all, {all[0]}), all[1], 1, 1);
        CHECK(v.is_root());
    }
    std::printf("D ok\nall tree_view checks passed\n");
    return 0;
}
