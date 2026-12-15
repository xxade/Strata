// CPU-only tests for the idempotent conversation cache's loader (include/strata/core/idempotent_loader.hpp,
// docs/IDEMPOTENT_CACHE_MODE.md): a stopped load keeps its job and continues, a dropped job's progress goes with
// it, an identity change or a corrupt file fails the job.  Built with -DSTRATA_BUILD_CONVERSATION_TESTS=ON.
#include "strata/core/idempotent_loader.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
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

ConversationBuffer filled(size_t n, uint8_t seed, unsigned mul) {
    ConversationBuffer b;
    b.resize(n);
    b.visit(0, n, [&](uint8_t* p, size_t c, size_t at) {
        for (size_t i = 0; i < c; ++i) p[i] = uint8_t((at + i) * mul + seed);
        return true;
    });
    return b;
}

SavedConversation sample(int layers) {
    SavedConversation s;
    for (size_t i = 0; i < s.geometry.size(); ++i) s.geometry[i] = int64_t(100 + i);
    s.layer_lo = 0; s.layer_hi = 48;
    s.cvec = false;
    s.live = checkpoint(100, 1);
    s.checkpoints.push_back(checkpoint(10, 2));
    for (int layer = 0; layer < layers; ++layer) {
        ConversationKv kv;
        kv.format = 2 + layer; kv.cells = 1024; kv.heads = 2; kv.head_dim = 256;
        kv.page_size = 64; kv.pooled_rows = 9; kv.idx_dim = 128;
        kv.k = filled(8192 + layer, uint8_t(layer), 131);
        kv.v = filled(2048 + layer, uint8_t(layer + 10), 37);
        kv.k_scale = filled(256, uint8_t(layer + 20), 11);
        kv.v_scale = filled(256, uint8_t(layer + 30), 17);
        kv.pooled = filled(1024, uint8_t(layer + 40), 23);
        s.kv.push_back(std::move(kv));
    }
    return s;
}

bool same(const SavedConversation& a, const SavedConversation& b) {
    if (a.geometry != b.geometry || a.layer_lo != b.layer_lo || a.layer_hi != b.layer_hi || a.cvec != b.cvec ||
        a.live.ids != b.live.ids || a.live.imgs != b.live.imgs || a.live.gdn != b.live.gdn ||
        a.live.ple != b.live.ple || a.live.tails != b.live.tails || a.live.dead != b.live.dead ||
        a.live.block_pos != b.live.block_pos || a.live.used != b.live.used ||
        a.checkpoints.size() != b.checkpoints.size() || a.kv.size() != b.kv.size())
        return false;
    for (size_t i = 0; i < a.checkpoints.size(); ++i) {
        const auto& x = a.checkpoints[i]; const auto& y = b.checkpoints[i];
        if (x.ids != y.ids || x.imgs != y.imgs || x.gdn != y.gdn || x.ple != y.ple || x.tails != y.tails ||
            x.dead != y.dead || x.block_pos != y.block_pos || x.used != y.used) return false;
    }
    for (size_t i = 0; i < a.kv.size(); ++i) {
        const auto& x = a.kv[i]; const auto& y = b.kv[i];
        if (x.format != y.format || x.cells != y.cells || x.heads != y.heads || x.head_dim != y.head_dim ||
            x.page_size != y.page_size || x.pooled_rows != y.pooled_rows || x.idx_dim != y.idx_dim ||
            !(x.k == y.k) || !(x.v == y.v) || !(x.k_scale == y.k_scale) || !(x.v_scale == y.v_scale) ||
            !(x.pooled == y.pooled)) return false;
    }
    return true;
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("strata-loader-test-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const SessionFileIdentity id{0x1111222233334444ull, 0x5555666677778888ull};
    const SavedConversation original = sample(3);
    const fs::path good = dir / "good.bin";
    size_t written = 0;
    std::string error;
    check(session_file_write(good.string(), original, id, written, error), "write succeeds");

    // 1. a whole load: Loaded, the image out, no job left
    {
        ConversationLoader loader;
        SavedConversation out;
        check(loader.load(good.string(), id, {}, out, error) == ConversationLoader::Outcome::Loaded,
              "a whole load succeeds");
        check(same(out, original), "the loaded image equals the sample");
        check(loader.jobs() == 0 && loader.held_bytes() == 0 && loader.progress_bytes(good.string()) == 0,
              "no job is left after a whole load");
    }

    // 2. a stopped load keeps its job and continues from the boundary
    {
        ConversationLoader loader;
        SessionReadLimits gated;
        int asked = 0;
        gated.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "budget"; return false; }   // five parts per layer: stop after layer 0
            return true;
        };
        SavedConversation out;
        check(loader.load(good.string(), id, gated, out, error) == ConversationLoader::Outcome::Stopped,
              "the gate stops the load");
        check(error.find("budget") != std::string::npos, "the stop carries the gate's reason");
        check(loader.jobs() == 1 && loader.held_bytes() > 0 && loader.progress_bytes(good.string()) > 0,
              "the job keeps its progress");
        check(out.kv.empty(), "the stopped load hands out nothing");
        // the same call again with the same gate: it would stop at the same boundary - the progress is real
        asked = 0;
        check(loader.load(good.string(), id, gated, out, error) == ConversationLoader::Outcome::Stopped,
              "the same gate stops it again");
        // the room is there: it continues and finishes
        SavedConversation out2;
        check(loader.load(good.string(), id, {}, out2, error) == ConversationLoader::Outcome::Loaded,
              "the open load continues and finishes");
        check(same(out2, original), "the continued image equals the sample");
        check(loader.jobs() == 0 && loader.held_bytes() == 0, "the job is gone after finishing");
    }

    // 3. a drop forgets the job: the next load starts over
    {
        ConversationLoader loader;
        SessionReadLimits gated;
        int asked = 0;
        gated.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "budget"; return false; }
            return true;
        };
        SavedConversation out;
        check(loader.load(good.string(), id, gated, out, error) == ConversationLoader::Outcome::Stopped,
              "the load stops");
        check(loader.drop(good.string()), "the drop finds the job");
        check(!loader.drop(good.string()), "the job is gone");
        check(loader.jobs() == 0 && loader.held_bytes() == 0 && loader.progress_bytes(good.string()) == 0,
              "the dropped job's progress goes with it");
        SavedConversation out2;
        check(loader.load(good.string(), id, {}, out2, error) == ConversationLoader::Outcome::Loaded,
              "the load starts over and finishes");
        check(same(out2, original), "the restarted image equals the sample");
    }

    // 4. an identity change fails the job (a model swap never restores another model's bytes)
    {
        ConversationLoader loader;
        SessionReadLimits gated;
        int asked = 0;
        gated.admit_part = [&](uint64_t, std::string& why) {
            if (++asked > 5) { why = "budget"; return false; }
            return true;
        };
        SavedConversation out;
        check(loader.load(good.string(), id, gated, out, error) == ConversationLoader::Outcome::Stopped,
              "the load stops");
        const SessionFileIdentity other{0x9999999999999999ull, id.config};
        SavedConversation out2;
        check(loader.load(good.string(), other, {}, out2, error) == ConversationLoader::Outcome::Failed,
              "the identity change fails the job");
        check(error.find("identity") != std::string::npos, "the failure says why");
        check(loader.jobs() == 0, "the job is gone");
    }

    // 5. a corrupt file fails the job (the caller drops the SSD entry)
    {
        const fs::path torn = dir / "torn.bin";
        std::vector<char> d;
        {
            // copy and flip a byte inside the payload
            std::ifstream in(good, std::ios::binary);
            d.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
        }
        d[d.size() / 2] = char(d[d.size() / 2] ^ 0x40);
        {
            std::ofstream out(torn, std::ios::binary | std::ios::trunc);
            out.write(d.data(), (std::streamsize) d.size());
        }
        ConversationLoader loader;
        SavedConversation out;
        check(loader.load(torn.string(), id, {}, out, error) == ConversationLoader::Outcome::Failed,
              "the corrupt file fails the load");
        check(loader.jobs() == 0, "the failed job is gone");
    }

    // the append-only KV log (a .kvlog path): the loader loads it by kv_log_load_resume, stop/continue at page
    // boundaries, and a corrupt log fails the load (phase A-prime)
    {
        const fs::path log = dir / "conv-log.kvlog";
        const kv_log::KvGeometry geo;
        size_t parts[5];
        kv_log::page_part_sizes(geo, 4, parts);
        const size_t payload_sz = parts[0] + parts[1] + parts[2] + parts[3] + parts[4];
        std::string payload(payload_sz, '\0');
        kv_log::LogWriter w(log.string(), id, 2, 4, 5);
        std::string err;
        check(w.open(err), "the log writer opens");
        // two page flushes: page 0 and page 1, two layers each
        auto mkrec = [&](uint32_t layer, uint32_t page) {
            kv_log::Record r;
            r.layer = layer; r.page_idx = page; r.n_cells = 4; r.format = 5; r.len = payload_sz; r.payload = payload;
            return r;
        };
        check(w.append({mkrec(0, 0), mkrec(1, 0)}, err), "page 0 appends");
        check(w.append({mkrec(0, 1), mkrec(1, 1)}, err), "page 1 appends");
        ConversationLoader loader;
        SavedConversation out;
        check(loader.load(log.string(), id, {}, out, error) == ConversationLoader::Outcome::Loaded,
              "the log loads whole");
        check(out.kv.size() == 2 && out.kv[0].cells == 8, "the log's image has 2 layers, 8 cells");
        check(loader.jobs() == 0, "the loaded job is gone");
    }

    std::fprintf(stderr, "loader test: %d checks passed\n", checks);
    return 0;
}