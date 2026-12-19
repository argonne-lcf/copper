#ifndef COPPER_TREE_STATE_H
#define COPPER_TREE_STATE_H

// Process-wide, swappable tree view (no Thallium, no logging; unit tested in
// tests/test_tree_state.cpp).
//
// Two inputs change the view:
//   * mark_dead(addr): this daemon saw `addr` fail (forward error/timeout or a
//     failed health probe). The view is rebuilt locally from the current
//     epoch's members minus every locally-dead node. This is the immediate
//     "inform node failure and rebuild the tree" step; it needs no
//     coordination because every view keeps original order (tree_view.h):
//     parents always have a lower original rank, so views that differ between
//     nodes cannot form a forwarding loop.
//   * apply(epoch, members): the supervisor's authoritative membership. Newer
//     epochs replace the member list and clear local dead marks (the
//     supervisor re-probed everything); equal/older epochs are ignored.
//
// Readers take a shared_ptr snapshot; a swap never mutates a published
// snapshot, so a handler keeps a consistent view for the whole request.
// The mutex is an OS mutex held only for O(N) list work (no RPC, no I/O,
// no logging), the same rule as the ENOENT TTL map.

#include "tree_view.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace CopperTree {

inline std::uint64_t fingerprint(const std::vector<std::string>& members, const int trees) {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const unsigned char c) {
        h ^= c;
        h *= 1099511628211ULL;
    };
    for(const auto& m : members) {
        for(const char c : m)
            mix(static_cast<unsigned char>(c));
        mix('\n');
    }
    for(const char c : std::to_string(trees))
        mix(static_cast<unsigned char>(c));
    return h;
}

struct Snapshot {
    TreeView view;                       // routing view (members minus local dead)
    std::uint64_t epoch = 0;             // supervisor epoch the members came from
    std::uint64_t generation = 0;        // bumps on every swap (epoch or local rebuild)
    std::vector<std::string> local_dead; // nodes this daemon removed itself
    bool member = true;                  // false: this node was evicted by the supervisor
    bool authoritative_root = false;     // root in the supervisor's epoch view (no local marks)
    std::uint64_t epoch_fingerprint = 0; // fingerprint(epoch members, trees)
    int trees = 1;
    bool contains(const std::string& addr) const {
        return std::find(view.members.begin(), view.members.end(), addr) != view.members.end();
    }
};

class TreeState {
    public:
    enum class Apply { applied, stale, not_member, invalid };

    void init(const std::vector<std::string>& members, const std::string& my_addr, const int trees, const std::uint64_t epoch = 0) {
        std::lock_guard<std::mutex> g(mtx_);
        me_ = my_addr;
        trees_ = trees;
        base_ = members;
        epoch_ = epoch;
        dead_.clear();
        member_ = std::find(base_.begin(), base_.end(), me_) != base_.end();
        rebuild_locked();
    }

    std::shared_ptr<const Snapshot> current() const {
        std::lock_guard<std::mutex> g(mtx_);
        return cur_;
    }

    // Returns true when the view changed. Never removes this node itself, and
    // ignores addresses that are not in the current routing view.
    bool mark_dead(const std::string& addr) {
        std::lock_guard<std::mutex> g(mtx_);
        if(!cur_ || addr == me_ || !cur_->contains(addr))
            return false;
        dead_.push_back(addr);
        rebuild_locked();
        return true;
    }

    Apply apply(const std::uint64_t epoch, const std::vector<std::string>& members) {
        std::lock_guard<std::mutex> g(mtx_);
        // Callers validate order/duplicates against the original address list
        // before calling (outside this lock); here only the cheap checks.
        if(members.empty())
            return Apply::invalid;
        if(epoch <= epoch_)
            return Apply::stale;
        base_ = members;
        epoch_ = epoch;
        dead_.clear();
        member_ = std::find(base_.begin(), base_.end(), me_) != base_.end();
        rebuild_locked();
        return member_ ? Apply::applied : Apply::not_member;
    }

    private:
    void rebuild_locked() {
        auto s = std::make_shared<Snapshot>();
        s->epoch = epoch_;
        s->generation = ++generation_;
        s->local_dead = dead_;
        s->member = member_;
        s->trees = trees_;
        s->epoch_fingerprint = fingerprint(base_, trees_);
        if(!member_) {
            // Evicted: route nothing through the tree; the caller decides between
            // direct storage and -EIO. view.ancestors stays empty (is_root()).
            s->view.epoch = epoch_;
            s->view.my_addr = me_;
            s->view.members = {me_};
            s->view.segment = {me_};
            s->authoritative_root = false;
        } else {
            const auto members = without(base_, dead_);
            const int t = std::max(1, std::min<int>(trees_, static_cast<int>(members.size())));
            s->view = build_view(members, me_, t, epoch_);
            const int bt = std::max(1, std::min<int>(trees_, static_cast<int>(base_.size())));
            s->authoritative_root = build_view(base_, me_, bt, epoch_).is_root();
        }
        cur_ = std::move(s);
    }

    mutable std::mutex mtx_;
    std::shared_ptr<const Snapshot> cur_;
    std::vector<std::string> base_;
    std::vector<std::string> dead_;
    std::string me_;
    int trees_ = 1;
    std::uint64_t epoch_ = 0;
    std::uint64_t generation_ = 0;
    bool member_ = true;
};

} // namespace CopperTree

#endif // COPPER_TREE_STATE_H
