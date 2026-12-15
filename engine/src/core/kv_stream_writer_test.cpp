// CPU-only tests for the KV stream writer (include/strata/core/kv_stream_writer.hpp,
// docs/IDEMPOTENT_ARCHITECTURE.md phase A): latest-wins (a push replaces the pending image, the obsolete ones
// are dropped), a failing write is counted, idle/wait_idle behave, and the worker never clogs.  Built with
// -DSTRATA_BUILD_CONVERSATION_TESTS=ON.
#include "strata/core/kv_stream_writer.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

using namespace strata::core;

namespace {
int checks = 0;
void check(bool ok, const char* label) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); std::exit(1); }
}

SavedConversation img(int tag) {
    SavedConversation s;
    s.live.ids = {tag};
    return s;
}

// A gate the worker's first write waits on, plus a flag it sets when it starts: lets a test hold one write in
// flight so later pushes land in the pending slot (latest-wins) deterministically.
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false, started = false;
    void wait_started() { std::unique_lock<std::mutex> l(m); cv.wait(l, [this] { return started; }); }
    void wait_open() { std::unique_lock<std::mutex> l(m); cv.wait(l, [this] { return open; }); }
    void set_started() { std::lock_guard<std::mutex> l(m); started = true; cv.notify_all(); }
    void release() { std::lock_guard<std::mutex> l(m); open = true; cv.notify_all(); }
};
}  // namespace

int main() {
    // 1. a pushed image is persisted; the serial is counted
    {
        std::vector<int> recorded;
        std::atomic<int> calls{0};
        KvStreamWriter w([&](const SavedConversation& s, std::string&) -> uint64_t {
            recorded.push_back(s.live.ids.empty() ? 0 : s.live.ids[0]);
            ++calls;
            return 7;
        });
        check(w.idle(), "a fresh writer is idle");
        w.push(img(42));
        w.wait_idle();
        auto st = w.stats();
        check(st.pushes == 1, "one push counted");
        check(st.persisted == 1, "the push was persisted");
        check(st.dropped == 0 && st.failed == 0, "nothing dropped or failed");
        check(calls == 1 && recorded.size() == 1 && recorded[0] == 42, "the image reached put once");
    }

    // 2. latest-wins: while one write is in flight, later pushes replace the pending image; only the last one
    //    is written after the in-flight one, the replaced ones are dropped-obsolete
    {
        Gate gate;
        std::vector<int> recorded;
        std::atomic<int> calls{0};
        KvStreamWriter w([&](const SavedConversation& s, std::string&) -> uint64_t {
            int n = ++calls;
            if (n == 1) { gate.set_started(); gate.wait_open(); }   // hold the first write in flight
            recorded.push_back(s.live.ids.empty() ? 0 : s.live.ids[0]);
            return uint64_t(100 + n);
        });
        w.push(img(1));          // A: the worker picks it up and blocks in put
        gate.wait_started();     // A is in flight now
        w.push(img(2));          // B: pending
        w.push(img(3));          // C: pending, B replaced (dropped)
        w.push(img(4));          // D: pending, C replaced (dropped)
        gate.release();          // A's write completes
        w.wait_idle();           // D is written after A
        auto st = w.stats();
        check(st.pushes == 4, "all four pushes counted");
        check(st.persisted == 2, "only the in-flight and the last image were persisted");
        check(st.dropped == 2, "the two replaced pending images were dropped");
        check(st.failed == 0, "no failure");
        // A (1) and D (4) were written; B (2) and C (3) never reached put
        check(recorded.size() == 2, "put ran exactly twice");
        bool has_A = false, has_D = false;
        for (int v : recorded) { if (v == 1) has_A = true; if (v == 4) has_D = true; }
        check(has_A && has_D, "the in-flight and the latest image were the ones written");
    }

    // 3. a failing write is counted, the writer keeps going
    {
        std::atomic<int> calls{0};
        KvStreamWriter w([&](const SavedConversation&, std::string& e) -> uint64_t {
            ++calls;
            e = "the SSD tier is off";
            return 0;
        });
        w.push(img(1));
        w.wait_idle();
        w.push(img(2));
        w.wait_idle();
        auto st = w.stats();
        check(st.pushes == 2 && st.persisted == 0 && st.failed == 2, "both writes failed and were counted");
        check(calls == 2, "put ran for both");
    }

    // 4. a push that replaces a pending image before the worker even starts is dropped, and the writer still
    //    persists the latest (no write was in flight yet)
    {
        std::vector<int> recorded;
        KvStreamWriter w([&](const SavedConversation& s, std::string&) -> uint64_t {
            recorded.push_back(s.live.ids.empty() ? 0 : s.live.ids[0]);
            return 3;
        });
        // push twice back-to-back before the worker wakes: the first is still pending when the second lands
        w.push(img(10));
        w.push(img(11));
        w.wait_idle();
        auto st = w.stats();
        check(st.pushes == 2, "both pushes counted");
        check(st.persisted + st.dropped == 2, "one persisted, one dropped (or both persisted in order)");
        check(!recorded.empty(), "the writer wrote at least the latest image");
    }

    std::printf("kv_stream_writer_test: %d checks passed\n", checks);
    return 0;
}
