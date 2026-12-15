// P4 (docs/PARKING_REWORK_PLAN.md): session_file_read_prefix returns the longest prefix of a session file a
// checkpoint at or below max_tokens covers, resuming at that checkpoint; the whole read stays whole.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "strata/core/conversation_file.hpp"

namespace {
namespace fs = std::filesystem;
using namespace strata::core;

size_t checks = 0;
void check(bool ok, const char* label) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); std::exit(1); }
}

std::vector<uint8_t> bytes_of(size_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t(i * 7u + seed);
    return v;
}

ConversationBuffer buf_of(const std::vector<uint8_t>& v) {
    ConversationBuffer b;
    b.resize(v.size());
    if (!v.empty())
        b.visit(0, v.size(), [&](uint8_t* p, size_t c, size_t at) {
            std::memcpy(p, v.data() + at, c);
            return true;
        });
    return b;
}

std::vector<uint8_t> get(const ConversationBuffer& b) {
    std::vector<uint8_t> v(b.size());
    if (!v.empty())
        b.visit(0, v.size(), [&](const uint8_t* p, size_t c, size_t at) {
            std::memcpy(v.data() + at, p, c);
            return true;
        });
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

// live 1000 tokens, checkpoints at 10 and 500; two K/V layers, 1024 cells, page 64; layer 0 has 9 pooled
// rows, layer 1 none.  k/v are 8 bytes a cell so a prefix truncates them linearly.
SavedConversation sample() {
    SavedConversation s;
    for (size_t i = 0; i < s.geometry.size(); ++i) s.geometry[i] = int64_t(100 + i);
    s.layer_lo = 0; s.layer_hi = 48;
    s.cvec = false;
    s.live = checkpoint(1000, 1);
    s.checkpoints.push_back(checkpoint(10, 2));
    s.checkpoints.push_back(checkpoint(500, 3));
    for (int layer = 0; layer < 2; ++layer) {
        ConversationKv kv;
        kv.format = 2 + layer; kv.cells = 1024; kv.heads = 2; kv.head_dim = 256;
        kv.page_size = 64; kv.pooled_rows = layer == 0 ? 9 : 0; kv.idx_dim = 128;
        kv.k = buf_of(bytes_of(8192, uint8_t(layer)));
        kv.v = buf_of(bytes_of(8192, uint8_t(layer + 10)));
        kv.k_scale = buf_of(bytes_of(1024, uint8_t(layer + 20)));
        kv.v_scale = buf_of(bytes_of(1024, uint8_t(layer + 30)));
        kv.pooled = buf_of(bytes_of(layer == 0 ? 9 * 128 * 4 : 0, uint8_t(layer + 40)));
        s.kv.push_back(std::move(kv));
    }
    return s;
}

bool same_kv(const ConversationKv& a, const ConversationKv& b) {
    return a.format == b.format && a.cells == b.cells && a.heads == b.heads && a.head_dim == b.head_dim &&
           a.page_size == b.page_size && a.pooled_rows == b.pooled_rows && a.idx_dim == b.idx_dim &&
           get(a.k) == get(b.k) && get(a.v) == get(b.v) && get(a.k_scale) == get(b.k_scale) &&
           get(a.v_scale) == get(b.v_scale) && get(a.pooled) == get(b.pooled);
}

bool same_ckpt(const ConversationCheckpoint& a, const ConversationCheckpoint& b) {
    return a.ids == b.ids && a.imgs == b.imgs && a.gdn == b.gdn && a.ple == b.ple && a.tails == b.tails &&
           a.dead == b.dead && a.block_pos == b.block_pos && a.used == b.used;
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("strata-prefix-test-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const SessionFileIdentity id{0x1111222233334444ull, 0x5555666677778888ull};
    const SavedConversation original = sample();
    const fs::path good = dir / "good.bin";
    size_t written = 0;
    std::string error;
    check(session_file_write(good.string(), original, id, written, error), "write succeeds");

    // the whole read still reads the whole file
    SavedConversation whole;
    size_t wb = 0;
    check(session_file_read(good.string(), id, whole, wb, error), "whole read succeeds");
    check(whole.live.ids.size() == 1000 && whole.checkpoints.size() == 2, "whole read keeps live and chain");

    // a prefix at a checkpoint boundary: the deepest checkpoint at or below 600 is 500
    SavedConversation pre;
    std::string perr;
    SessionStatus psts;
    const bool pre_ok = session_file_read_prefix(good.string(), id, 600, pre, wb, perr, {}, &psts);
    if (!pre_ok) std::fprintf(stderr, "  prefix read refused: %s (status %s)\n", perr.c_str(), session_error_name(psts.error));
    check(pre_ok, "prefix read succeeds");
    check(pre.live.ids.size() == 500, "prefix resumes at the 500-token checkpoint");
    check(pre.checkpoints.size() == 2 && pre.checkpoints[0].ids.size() == 10 && pre.checkpoints[1].ids.size() == 500,
          "prefix keeps the chain up to and including the resume point");
    check(pre.kv.size() == 2, "prefix keeps both layers");
    check(pre.kv[0].cells == 512, "prefix truncates cells to whole pages below the checkpoint");
    const std::vector<uint8_t> wk = get(original.kv[0].k), pk = get(pre.kv[0].k);
    check(pk.size() == 4096 && std::equal(pk.begin(), pk.end(), wk.begin()),
          "prefix k/v parts are the file's own leading bytes");
    check(pre.kv[0].k_scale.size() == 512 && pre.kv[0].v_scale.size() == 512, "prefix scales truncate linearly");
    check(pre.kv[0].pooled_rows == 5 && pre.kv[0].pooled.size() == 5 * 128 * 4, "prefix pooled rows follow the token count");
    check(pre.kv[1].pooled_rows == 0 && pre.kv[1].pooled.empty(), "a layer without pooled rows stays without");
    check(pre.geometry == original.geometry && pre.layer_lo == original.layer_lo, "prefix keeps the geometry");

    // a prefix that fits the live state reads the whole file
    SavedConversation full;
    check(session_file_read_prefix(good.string(), id, 1000, full, wb, error), "prefix of the whole file succeeds");
    check(full.live.ids.size() == 1000 && full.checkpoints.size() == 2 && full.kv[0].cells == 1024,
          "a fitting prefix is the whole read");
    check(same_ckpt(full.live, original.live) && same_kv(full.kv[0], original.kv[0]) &&
          same_kv(full.kv[1], original.kv[1]), "a fitting prefix equals the whole image");

    // no checkpoint below the request: refused, nothing allocated
    SavedConversation none;
    check(!session_file_read_prefix(good.string(), id, 5, none, wb, perr), "a prefix below the first checkpoint is refused");
    check(perr.find("no checkpoint") != std::string::npos, "the refusal names the reason");

    // a RAM refusal comes through limits.admit, so the caller can keep the entry
    SessionReadLimits tight;
    tight.admit = [](uint64_t, std::string& w) { w = "not enough RAM to read it"; return false; };
    SavedConversation refused;
    check(!session_file_read_prefix(good.string(), id, 600, refused, wb, perr, tight), "a RAM refusal fails the prefix read");
    check(perr.find("not enough RAM") != std::string::npos, "the refusal carries the gate's words");

    // another geometry is refused before any K/V is read
    SessionReadLimits other;
    other.geometry = original.geometry;
    for (auto& g : *other.geometry) g += 1;
    SavedConversation wrong;
    check(!session_file_read_prefix(good.string(), id, 600, wrong, wb, perr, other), "another geometry is refused");

    std::printf("conversation_file_prefix_test: %zu checks ok\n", checks);
    return 0;
}
