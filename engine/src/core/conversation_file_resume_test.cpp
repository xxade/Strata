// CPU-only tests for the RESUMABLE session load (include/strata/core/conversation_file.hpp,
// docs/IDEMPOTENT_CACHE_MODE.md): a load stopped at a K/V layer boundary continues from there, the resumed image
// equals the whole read's, and a corrupt file fails closed.  Built with -DSTRATA_BUILD_CONVERSATION_TESTS=ON.
#include "strata/core/conversation_file.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace strata::core;
namespace fs = std::filesystem;

namespace {
int checks = 0;
void check(bool ok, const char* label) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); std::exit(1); }
}

ConversationBuffer pattern(size_t n, uint8_t seed) {
    ConversationBuffer b;
    b.resize(n);
    b.visit(0, n, [&](uint8_t* p, size_t c, size_t at) {
        for (size_t i = 0; i < c; ++i) p[i] = uint8_t((at + i) * 131u + seed);
        return true;
    });
    return b;
}

std::vector<uint8_t> bytes_of(size_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t(i * 7u + seed);
    return v;
}

ConversationCheckpoint checkpoint(size_t tokens, uint8_t seed) {
    ConversationCheckpoint c;
    for (size_t i = 0; i < tokens; ++i) c.ids.push_back(int32_t(1000 + i));
    c.imgs = {{3, 0x1234567890abcdefull ^ seed}};
    c.gdn = bytes_of(4099, seed);
    c.ple = bytes_of(77, seed + 1);
    c.tails = bytes_of(301, seed + 2);
    c.dead = bytes_of(64, seed + 3);
    c.block_pos = bytes_of(8, seed + 4);
    c.used = 42 + seed;
    return c;
}

SavedConversation sample() {
    SavedConversation s;
    for (size_t i = 0; i < s.geometry.size(); ++i) s.geometry[i] = int64_t(100 + i);
    s.layer_lo = 0; s.layer_hi = 48;
    s.cvec = false;
    s.live = checkpoint(1000, 1);
    s.checkpoints.push_back(checkpoint(10, 2));
    s.checkpoints.push_back(checkpoint(500, 3));
    for (int layer = 0; layer < 3; ++layer) {
        ConversationKv kv;
        kv.format = 2 + layer; kv.cells = 1024; kv.heads = 2; kv.head_dim = 256;
        kv.page_size = 64; kv.pooled_rows = layer == 2 ? 0 : 9; kv.idx_dim = 128;
        // > 16 MiB so the buffer spans several segments
        kv.k = pattern(layer == 0 ? (17u << 20) + 5 : 4096, uint8_t(layer));
        kv.v = pattern(4096 + layer, uint8_t(layer + 10));
        kv.k_scale = pattern(layer == 1 ? 0 : 512, uint8_t(layer + 20));
        kv.v_scale = pattern(512, uint8_t(layer + 30));
        kv.pooled = pattern(layer == 2 ? 0 : 9 * 128 * 4, uint8_t(layer + 40));
        s.kv.push_back(std::move(kv));
    }
    return s;
}

bool same_checkpoint(const ConversationCheckpoint& a, const ConversationCheckpoint& b) {
    return a.ids == b.ids && a.imgs == b.imgs && a.gdn == b.gdn && a.ple == b.ple && a.tails == b.tails &&
           a.dead == b.dead && a.block_pos == b.block_pos && a.used == b.used && b.stage_parts.empty();
}

bool same(const SavedConversation& a, const SavedConversation& b) {
    if (a.geometry != b.geometry || a.layer_lo != b.layer_lo || a.layer_hi != b.layer_hi || a.cvec != b.cvec ||
        !same_checkpoint(a.live, b.live) || a.checkpoints.size() != b.checkpoints.size() || a.kv.size() != b.kv.size())
        return false;
    for (size_t i = 0; i < a.checkpoints.size(); ++i)
        if (!same_checkpoint(a.checkpoints[i], b.checkpoints[i])) return false;
    for (size_t i = 0; i < a.kv.size(); ++i) {
        const auto& x = a.kv[i]; const auto& y = b.kv[i];
        if (x.format != y.format || x.cells != y.cells || x.heads != y.heads || x.head_dim != y.head_dim ||
            x.page_size != y.page_size || x.pooled_rows != y.pooled_rows || x.idx_dim != y.idx_dim ||
            !(x.k == y.k) || !(x.v == y.v) || !(x.k_scale == y.k_scale) || !(x.v_scale == y.v_scale) ||
            !(x.pooled == y.pooled)) return false;
    }
    return true;
}

std::vector<char> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
void spit(const fs::path& p, const std::vector<char>& d) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(d.data(), (std::streamsize) d.size());
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("strata-resume-test-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const SessionFileIdentity id{0x1111222233334444ull, 0x5555666677778888ull};
    const SavedConversation original = sample();
    const fs::path good = dir / "good.bin";

    size_t written = 0;
    std::string error;
    check(session_file_write(good.string(), original, id, written, error), "write succeeds");
    check(written > (17u << 20), "the file holds the sample");

    // the whole read: the baseline every resumed load must equal (and the refactor's regression check)
    SavedConversation whole;
    size_t bytes = 0;
    check(session_file_read(good.string(), id, whole, bytes, error), "whole read succeeds");
    check(same(whole, original), "whole read equals the sample");

    // 1. a gate that refuses after the first layer's five parts: the load stops at the first layer boundary,
    //    keeps its progress (the gate is asked per K/V part - five per layer)
    {
        SessionReadLimits lim;
        int asked = 0;
        lim.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "budget exhausted"; return false; }   // five parts per layer
            return true;
        };
        SessionLoadState st;
        SessionStatus status;
        check(!session_file_load_resume(good.string(), id, st, error, lim, &status), "the gate stops the load");
        check(status.error == SessionError::memory, "a gate stop is a memory-class stop");
        check(error.find("budget exhausted") != std::string::npos, "the stop carries the gate's reason");
        check(st.prefix_done && st.layers_done == 1 && !st.complete, "the state sits at the first layer boundary");
        check(st.layers_total == 3, "the state knows the file's layer count");
        check(st.image.kv.size() == 3, "the image is sized for all layers");
        check(st.image.kv[0].k.size() == original.kv[0].k.size(), "the first layer is parsed");
        check(st.image.kv[1].k.empty() && st.image.kv[2].k.empty(), "the rest is not");
        check(!st.image.live.ids.empty(), "the live state is parsed");

        // 2. resume with no gate: it continues from the boundary and finishes
        SessionReadLimits open;
        check(session_file_load_resume(good.string(), id, st, error, open, &status), "the resume completes");
        check(status.error == SessionError::none, "a completed load reports none");
        check(st.complete, "the state is complete");
        check(same(st.image, whole), "the resumed image equals the whole read");

        // 3. idempotent: calling it again on a complete state does nothing
        check(session_file_load_resume(good.string(), id, st, error, open, &status), "resume on complete is a no-op");
        check(same(st.image, whole), "the complete state is unchanged");
    }

    // 4. a stop at EVERY layer boundary (0, 1, 2 layers in; the last completes in one call): each continues to
    //    the same image
    for (int stop_parts : {0, 5, 10, 15}) {
        SessionLoadState st;
        SessionStatus status;
        int asked = 0;
        SessionReadLimits gated;
        gated.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > stop_parts) { why = "stop"; return false; }
            return true;
        };
        const bool done_at_once = session_file_load_resume(good.string(), id, st, error, gated, &status);
        if (stop_parts < 15) {
            check(!done_at_once, "the gated load stops");
            check(st.layers_done == (uint64_t) (stop_parts / 5), "it stops at the asked boundary");
            check(status.error == SessionError::memory, "the stop is memory-class");
        } else {
            check(done_at_once && st.complete, "admitting every part completes in one call");
        }
        // continue with no gate until complete
        int guard = 0;
        SessionReadLimits open;
        while (!st.complete) {
            check(session_file_load_resume(good.string(), id, st, error, open, &status), "the resume completes");
            check(++guard < 8, "the resume converges");
        }
        check(same(st.image, whole), "the image after a stop/resume cycle");
    }

    // 5. a cancel-style stop: the gate's answer flips mid-load (an interrupted request), then the load resumes
    {
        SessionLoadState st;
        SessionStatus status;
        bool cancel = true;
        int asked = 0;
        SessionReadLimits lim;
        lim.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5 && cancel) { why = "cancelled"; return false; }   // the first layer in, then the cancel
            return true;
        };
        check(!session_file_load_resume(good.string(), id, st, error, lim, &status), "the cancelled load stops");
        check(status.error == SessionError::memory, "the cancel is a memory-class stop");
        check(st.layers_done == 1, "the cancel stopped it at the first boundary");
        check(error.find("cancelled") != std::string::npos, "the stop carries the cancel's reason");
        // the request comes back: the gate opens, the load continues from the boundary
        cancel = false;
        SessionReadLimits open;
        check(session_file_load_resume(good.string(), id, st, error, open, &status), "the resume completes");
        check(same(st.image, whole), "the image after the cancel/resume cycle");
    }

    // 6. a torn file fails closed: a byte inside the payload, read only by the resume, breaks the checksum
    {
        const fs::path torn = dir / "torn.bin";
        std::vector<char> d = slurp(good);
        d[d.size() / 2] = char(d[d.size() / 2] ^ 0x40);   // inside the payload (the header/trailer are tiny)
        spit(torn, d);
        SessionReadLimits lim;
        int asked = 0;
        // the torn byte sits inside the first layer's data: the first pass reads it (a flipped byte does not break
        // the structure), the hasher's snapshot covers it, and the resume's trailer check must catch it
        lim.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "stop"; return false; }
            return true;
        };
        SessionLoadState st;
        SessionStatus status;
        check(!session_file_load_resume(torn.string(), id, st, error, lim, &status), "the first pass stops at the gate");
        check(st.layers_done == 1, "it stopped at the first boundary");
        SessionReadLimits open;
        check(!session_file_load_resume(torn.string(), id, st, error, open, &status), "the resume fails on the torn file");
        check(!st.complete, "a torn load never completes");
        check(error.find("checksum") != std::string::npos || status.error == SessionError::invalid,
              "the failure is the payload checksum (or an invalid file)");
    }

    // 7. another identity is refused before any payload is read, and the state stays fresh
    {
        const SessionFileIdentity other{0x9999999999999999ull, id.config};
        SessionLoadState st;
        SessionStatus status;
        check(!session_file_load_resume(good.string(), other, st, error, {}, &status), "another identity is refused");
        check(status.error == SessionError::invalid, "the refusal is invalid-class");
        check(error.find("fingerprint") != std::string::npos, "the refusal says why");
        check(!st.prefix_done && !st.complete && st.image.kv.empty(), "the state stays fresh");
    }

    // 8. progress reports on a resumed load: the total is the file size, and the resume reports too
    {
        uint64_t last_done = 0, last_total = 0;
        int reports = 0;
        auto tick = [&](uint64_t done, uint64_t total) { last_done = done; last_total = total; ++reports; };
        SessionReadLimits lim;
        lim.progress = tick;
        int asked = 0;
        lim.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "stop"; return false; }
            return true;
        };
        SessionLoadState st;
        check(!session_file_load_resume(good.string(), id, st, error, lim), "the first pass stops at the gate");
        check(reports > 0 && last_total == written, "the first pass reports progress over the file");
        const int reports_first = reports;
        SessionReadLimits open;
        open.progress = tick;
        check(session_file_load_resume(good.string(), id, st, error, open), "the resume completes");
        check(reports > reports_first, "the resume reports progress");
        check(last_total == written && last_done <= written, "the progress total is the file size");
    }

    std::fprintf(stderr, "resume test: %d checks passed\n", checks);
    return 0;
}