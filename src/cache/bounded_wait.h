#ifndef COPPER_BOUNDED_WAIT_H
#define COPPER_BOUNDED_WAIT_H

#include <utility>

// Waits for an async RPC response on Copper's own clock.
//
// A Thallium/Margo timed RPC relies on Mercury cancelling the operation when
// its timer fires. On Aurora (job 9242604, x4401c6s0b0n0) one rpc_is_ready
// probe to a startup parent that had already exited never returned: it was
// called with a 5 s timeout and was still outstanding when the daemon was
// stopped about 5 minutes later. Because that probe held the startup
// readiness gate, the local FUSE request behind it never finished. The
// launcher then saw path=missing and dropped a healthy node.
//
// until_received polls `response.received()` and gives up at `deadline_ms`
// whether or not Mercury ever completes the operation. The caller then
// abandons the response (a reaper ULT waits for it) and treats it as a
// failed probe.
namespace BoundedWait {

// Response: has bool received(). Now: long long(). Step: void(int attempt),
// an Argobots-aware yield or sleep. Returns true once received, false at the
// deadline.
template <typename Response, typename Now, typename Step>
bool until_received(Response& response, const long long deadline_ms, Now&& now_ms, Step&& step) {
    for(int attempt = 0; !response.received(); ++attempt) {
        if(now_ms() >= deadline_ms)
            return false;
        step(attempt);
    }
    return true;
}

// Extra time given to Mercury past the RPC's own timeout before Copper stops
// waiting for it.
inline long long grace_ms(const long long rpc_timeout_ms) { return rpc_timeout_ms < 1000 ? rpc_timeout_ms : 1000; }

struct Outcome {
    bool received;  // false: Copper stopped waiting and abandoned the response
    bool value;     // the reply, valid only when received
};

// Starts one timed RPC and waits for it on Copper's clock.
//   start()             -> std::shared_ptr<Response> (Response: received(), wait())
//   abandon(shared_ptr) hands an unfinished response to a reaper; its
//                       destructor must not run on this ULT (it would block).
// wait() is only called on a response that has been received, so it cannot
// block. Exceptions from start() or wait() propagate (a Thallium timeout or
// HG error surfaces exactly as before).
template <typename Start, typename Abandon, typename Now, typename Step>
Outcome rpc_bounded(Start&& start, Abandon&& abandon, const long long rpc_timeout_ms, Now&& now_ms, Step&& step) {
    auto response = start();
    const long long deadline = now_ms() + rpc_timeout_ms + grace_ms(rpc_timeout_ms);
    if(!until_received(*response, deadline, now_ms, step)) {
        abandon(std::move(response));
        return Outcome{false, false};
    }
    return Outcome{true, static_cast<bool>(response->wait())};
}

} // namespace BoundedWait

#endif // COPPER_BOUNDED_WAIT_H
