#ifndef COPPER_ENDPOINT_CACHE_H
#define COPPER_ENDPOINT_CACHE_H

// Endpoints of tree peers, resolved lazily when a rebuilt view picks a new
// parent and kept until shutdown. Same lifetime rule as LeasedPtr (review r4
// finding 2): handlers hold a Lease while they use any endpoint (or a copy
// such as a provider_handle); close() stops new leases, waits (bounded) for
// running ones, then frees everything, or leaks on timeout rather than free
// under a live lease. Entries are never erased before close(), so a reference
// returned by Lease::get stays valid for the lease's lifetime.
//
// The lookup itself runs outside the mutex. Ep / Lookup are template
// parameters so tests/test_endpoint_cache.cpp needs no network.

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>

template <typename Ep> class EndpointCache {
    public:
    using Lookup = std::function<std::unique_ptr<Ep>(const std::string&)>;

    class Lease {
        public:
        explicit Lease(EndpointCache& owner) : owner_(owner) {
            std::lock_guard<std::mutex> g(owner_.mtx_);
            if(owner_.closed_)
                throw std::runtime_error("endpoint cache closed: shutdown in progress");
            ++owner_.users_;
        }
        ~Lease() {
            std::lock_guard<std::mutex> g(owner_.mtx_);
            --owner_.users_;
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        const Ep& get(const std::string& addr, const Lookup& lookup) {
            {
                std::lock_guard<std::mutex> g(owner_.mtx_);
                auto it = owner_.map_.find(addr);
                if(it != owner_.map_.end())
                    return *it->second;
            }
            std::unique_ptr<Ep> fresh = lookup(addr); // may throw; nothing inserted then
            if(!fresh)
                throw std::runtime_error("endpoint lookup returned null for " + addr);
            std::lock_guard<std::mutex> g(owner_.mtx_);
            auto [it, inserted] = owner_.map_.emplace(addr, std::move(fresh));
            if(inserted)
                ++owner_.lookups_;
            return *it->second; // a racing duplicate is dropped by `fresh`'s destructor
        }

        private:
        EndpointCache& owner_;
    };

    // Startup pre-resolution (before any handler runs).
    void insert(const std::string& addr, std::unique_ptr<Ep> ep) {
        std::lock_guard<std::mutex> g(mtx_);
        if(map_.emplace(addr, std::move(ep)).second)
            ++lookups_;
    }

    bool contains(const std::string& addr) const {
        std::lock_guard<std::mutex> g(mtx_);
        return map_.count(addr) != 0;
    }
    bool closed() const {
        std::lock_guard<std::mutex> g(mtx_);
        return closed_;
    }
    int users() const {
        std::lock_guard<std::mutex> g(mtx_);
        return users_;
    }
    long lookups() const {
        std::lock_guard<std::mutex> g(mtx_);
        return lookups_;
    }

    bool close(std::chrono::milliseconds timeout) {
        {
            std::lock_guard<std::mutex> g(mtx_);
            closed_ = true;
        }
        const auto end = std::chrono::steady_clock::now() + timeout;
        while(true) {
            {
                std::lock_guard<std::mutex> g(mtx_);
                if(users_ == 0) {
                    map_.clear();
                    return true;
                }
                if(std::chrono::steady_clock::now() >= end) {
                    for(auto& kv : map_)
                        (void)kv.second.release(); // never free under a live lease
                    map_.clear();
                    return false;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    private:
    mutable std::mutex mtx_;
    std::unordered_map<std::string, std::unique_ptr<Ep>> map_;
    bool closed_ = false;
    int users_ = 0;
    long lookups_ = 0;
};

#endif // COPPER_ENDPOINT_CACHE_H
