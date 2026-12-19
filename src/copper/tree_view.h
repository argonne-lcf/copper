#ifndef COPPER_TREE_VIEW_H
#define COPPER_TREE_VIEW_H

// Pure (no Thallium, no logging) description of this node's place in the
// overlay tree for one membership epoch.
//
// The layout is exactly what NodeTree::get_my_tree_segment + build_my_tree
// produce at startup (tests/test_tree_view.cpp checks the equivalence):
//   * the member list is split into `trees` segments: contiguous chunks of
//     n/trees addresses, with the n%trees leftover (last) addresses appended
//     one each to the first segments;
//   * inside a segment, node i's parent is node (i-1)/k (a level-order k-ary
//     heap), with k chosen from the segment size by fanout_for().
//
// Rebuild rule: a new epoch's member list is the previous list with failed
// nodes removed, ORIGINAL ORDER KEPT. Then every parent has a smaller
// original rank than its child in every epoch, so a request can only travel
// toward lower ranks even while nodes briefly disagree about the epoch: no
// forwarding loop is possible and the hop count is bounded.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace CopperTree {

inline int fanout_for(const std::size_t segment_size) {
    if(segment_size <= 31)
        return 2;
    if(segment_size <= 121)
        return 3;
    if(segment_size <= 341)
        return 4;
    if(segment_size <= 781)
        return 5;
    if(segment_size <= 1555)
        return 6;
    return 7;
}

// Same split as node_tree.cpp get_tree_segments().
inline std::vector<std::vector<std::string>> segments(const std::vector<std::string>& members, const int trees) {
    if(trees < 1)
        throw std::invalid_argument("trees must be >= 1");
    if(members.size() < static_cast<std::size_t>(trees))
        throw std::invalid_argument("tree segments exceed member count");
    const std::size_t per = members.size() / trees;
    const std::size_t full = per * trees;
    std::vector<std::vector<std::string>> out(trees);
    for(std::size_t i = 0; i < full; ++i)
        out[i / per].push_back(members[i]);
    for(std::size_t i = 0; i < members.size() - full; ++i)
        out[i].push_back(members[full + i]);
    return out;
}

struct TreeView {
    std::uint64_t epoch = 0;
    std::vector<std::string> members; // healthy addresses, original order
    std::string my_addr;
    std::vector<std::string> segment;   // my segment, tree order
    std::vector<std::string> ancestors; // parent first, segment root last; empty for a root
    bool is_root() const {
        return ancestors.empty();
    }
    const std::string& root_addr() const {
        return ancestors.empty() ? my_addr : ancestors.back();
    }
    const std::string* parent() const {
        return ancestors.empty() ? nullptr : &ancestors.front();
    }
};

// Throws std::invalid_argument when my_addr is not a member (a node that was
// removed from the membership must not build a view).
inline TreeView
build_view(const std::vector<std::string>& members, const std::string& my_addr, const int trees, const std::uint64_t epoch) {
    TreeView view;
    view.epoch = epoch;
    view.members = members;
    view.my_addr = my_addr;
    for(auto& seg : segments(members, trees)) {
        for(std::size_t i = 0; i < seg.size(); ++i) {
            if(seg[i] != my_addr)
                continue;
            const std::size_t k = static_cast<std::size_t>(fanout_for(seg.size()));
            for(std::size_t j = i; j != 0;) {
                j = (j - 1) / k;
                view.ancestors.push_back(seg[j]);
            }
            view.segment = std::move(seg);
            return view;
        }
    }
    throw std::invalid_argument("address " + my_addr + " is not a member of epoch " + std::to_string(epoch));
}

// Members of `previous` minus `failed`, original order kept.
inline std::vector<std::string> without(const std::vector<std::string>& previous, const std::vector<std::string>& failed) {
    std::vector<std::string> out;
    for(const auto& a : previous) {
        bool dead = false;
        for(const auto& f : failed)
            dead = dead || f == a;
        if(!dead)
            out.push_back(a);
    }
    return out;
}

} // namespace CopperTree

#endif // COPPER_TREE_VIEW_H
