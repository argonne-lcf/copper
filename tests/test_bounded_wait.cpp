// BoundedWait: Copper's own bound on a timed RPC.
//
// Job 9242604, x4401c6s0b0n0: an rpc_is_ready probe sent with a 5 s Thallium
// timeout to a startup parent that had already exited never returned. It held
// the startup readiness gate for about 5 minutes, the FUSE request behind it
// never finished, and the launcher dropped the healthy node as path=missing.
//
// Part A (pure): a response Mercury never completes is abandoned at
// timeout + grace, and the caller gets "not received" instead of waiting.
// Part B (real Thallium, built only with the runtime): rpc_bounded with real
// tl::async_response objects keeps the normal paths unchanged, i.e. a reply is
// returned and a Thallium timeout still surfaces as an exception.
#include "cache/bounded_wait.h"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#ifdef COPPER_TEST_THALLIUM
#include <thallium.hpp>
namespace tl = thallium;
#endif

#define CHECK(expr) do { if(!(expr)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while(0)
static void on_alarm(int) { const char m[] = "FAIL: hung (wait not bounded by Copper)\n"; (void)!write(2, m, sizeof m - 1); _exit(2); }
static long long now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct FakeResponse {
    long long complete_at_ms;  // <0: never (Mercury lost the operation)
    bool reply = true;
    bool waited = false;
    bool received() const { return complete_at_ms >= 0 && now_ms() >= complete_at_ms; }
    bool wait() {
        waited = true;
        // a real wait() on an operation Mercury never completes blocks forever
        while(!received()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return reply;
    }
};

static void part_a() {
    auto sleep_step = [](int) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
    CHECK(BoundedWait::grace_ms(5000) == 1000);
    CHECK(BoundedWait::grace_ms(200) == 200);

    // 1. never completed: abandoned at timeout + grace, wait() never called
    {
        std::shared_ptr<FakeResponse> abandoned;
        FakeResponse* raw = nullptr;
        const long long t0 = now_ms();
        const auto out = BoundedWait::rpc_bounded(
        [&] { auto r = std::make_shared<FakeResponse>(FakeResponse{-1}); raw = r.get(); return r; },
        [&](std::shared_ptr<FakeResponse> r) { abandoned = std::move(r); }, 300, now_ms, sleep_step);
        const long long took = now_ms() - t0;
        CHECK(!out.received);
        CHECK(abandoned && abandoned.get() == raw);  // handed to the reaper, still alive
        CHECK(!raw->waited);                          // never blocked in wait()
        CHECK(took >= 600 && took < 600 + 300);       // 300 ms timeout + 300 ms grace
        std::printf("A1: lost RPC abandoned after %lld ms (bound 600)\n", took);
    }
    // 2. completes in time: reply returned, nothing abandoned
    {
        bool abandoned = false;
        const auto out = BoundedWait::rpc_bounded(
        [&] { return std::make_shared<FakeResponse>(FakeResponse{now_ms() + 50, false}); },
        [&](std::shared_ptr<FakeResponse>) { abandoned = true; }, 300, now_ms, sleep_step);
        CHECK(out.received && out.value == false && !abandoned);
    }
    // 3. Mercury completes late but inside the grace: still received
    {
        const auto out = BoundedWait::rpc_bounded(
        [&] { return std::make_shared<FakeResponse>(FakeResponse{now_ms() + 400, true}); },
        [&](std::shared_ptr<FakeResponse>) { CHECK(false); }, 300, now_ms, sleep_step);
        CHECK(out.received && out.value);
    }
    // 4. until_received gives up exactly at the deadline
    {
        FakeResponse never{-1};
        const long long t0 = now_ms();
        CHECK(!BoundedWait::until_received(never, t0 + 100, now_ms, sleep_step));
        CHECK(now_ms() - t0 >= 100 && now_ms() - t0 < 250);
    }
    std::printf("PASS A: bounded wait\n");
}

#ifdef COPPER_TEST_THALLIUM
static void part_b() {
    tl::engine engine("na+sm", THALLIUM_SERVER_MODE, true, 1);
    std::atomic<bool> stop{false};
    tl::remote_procedure ready = engine.define("ready", [](const tl::request& req) { req.respond(true); });
    tl::remote_procedure silent = engine.define("silent", [&](const tl::request& req) {
        while(!stop.load()) tl::thread::sleep(engine, 5);
        req.respond(false);
    });
    tl::endpoint self = engine.lookup(static_cast<std::string>(engine.self()));
    auto step = [&](int) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
    auto abandon = [](std::shared_ptr<tl::async_response> r) { new std::shared_ptr<tl::async_response>(std::move(r)); };

    const auto ok = BoundedWait::rpc_bounded(
    [&] { return std::make_shared<tl::async_response>(ready.on(self).timed_async(std::chrono::milliseconds(2000))); },
    abandon, 2000, now_ms, step);
    CHECK(ok.received && ok.value);

    bool threw = false;
    const long long t0 = now_ms();
    try {
        (void)BoundedWait::rpc_bounded(
        [&] { return std::make_shared<tl::async_response>(silent.on(self).timed_async(std::chrono::milliseconds(300))); },
        abandon, 300, now_ms, step);
    } catch(const std::exception&) {
        threw = true;
    }
    const long long took = now_ms() - t0;
    stop = true;
    CHECK(threw);  // Mercury timed out normally: the Thallium timeout surfaces
    CHECK(took < 300 + 300 + 250);
    std::printf("PASS B: real Thallium reply and timeout through rpc_bounded (timeout after %lld ms)\n", took);
    tl::thread::sleep(engine, 50);
    engine.finalize();
}
#endif

int main() {
    std::signal(SIGALRM, on_alarm);
    alarm(30);
    part_a();
#ifdef COPPER_TEST_THALLIUM
    part_b();
#endif
    return 0;
}
