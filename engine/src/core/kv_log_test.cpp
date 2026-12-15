// CPU-only tests for the append-only KV log (include/strata/core/kv_log.hpp, docs/KV_LOG_FORMAT.md): the header
// round-trips and binds identity, page records append and replay (the last good record per layer+page wins), a
// torn write leaves the log valid up to the last good record, and the CRC detects corruption.  Built with
// -DSTRATA_BUILD_CONVERSATION_TESTS=ON.
#include "strata/core/kv_log.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace strata::core;
namespace fs = std::filesystem;
namespace kl = strata::core::kv_log;

namespace {
int checks = 0;
void check(bool ok, const char* label) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); std::exit(1); }
}
void check(bool ok, const std::string& label) {
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label.c_str()); std::exit(1); }
}

kl::Record rec(uint32_t layer, uint32_t page, uint32_t cells, const std::string& payload) {
    kl::Record r;
    r.layer = layer;
    r.page_idx = page;
    r.n_cells = cells;
    r.format = 5;
    r.len = (uint32_t) payload.size();
    r.payload = payload;
    return r;
}

std::string tmp_path(const char* name) {
    return (fs::temp_directory_path() / name).string();
}
}  // namespace

int main() {
    const SessionFileIdentity id{0xAAAAAAAA, 0xBBBBBBBB};

    // 1. header round-trips and binds identity
    {
        kl::Header h;
        h.model = id.model; h.config = id.config; h.n_qsa_layers = 12; h.page_size_cells = 4; h.format = 5;
        const std::string hb = kl::header_bytes(h);
        check(hb.size() == kl::kHeader, "the header is 64 bytes");
        kl::Header parsed;
        std::string err;
        check(kl::parse_header(hb, parsed, err), "the header parses");
        check(parsed.model == id.model && parsed.config == id.config, "identity round-trips");
        check(parsed.n_qsa_layers == 12 && parsed.page_size_cells == 4 && parsed.format == 5, "geometry round-trips");
        // a flipped bit fails the hash
        std::string bad = hb;
        bad[20] ^= 0x01;
        check(!kl::parse_header(bad, parsed, err), "a corrupt header fails the hash");
    }

    // 2. writer opens (atomic header), appends records, replay reconstructs them
    {
        const std::string path = tmp_path("kvlog_test1.kvlog");
        std::remove(path.c_str());
        kl::LogWriter w(path, id, 12, 4, 5);
        std::string err;
        check(w.open(err), "the writer opens: " + err);
        check(fs::exists(path), "the log file exists after open");
        // one page flush: 3 layers + the indexer row, page 0
        std::vector<kl::Record> flush = {rec(0, 0, 4, "k0v0s0"), rec(1, 0, 4, "k1v1s1"), rec(2, 0, 4, "k2v2s2"),
                                         rec(kl::kIdxLayerMarker, 0, 4, "idx0")};
        check(w.append(flush, err), "the first flush appends: " + err);
        // a second page flush: page 1
        std::vector<kl::Record> flush2 = {rec(0, 1, 4, "k0v0s0p1"), rec(1, 1, 4, "k1v1s1p1"), rec(2, 1, 4, "k2v2s2p1"),
                                          rec(kl::kIdxLayerMarker, 1, 4, "idx1")};
        check(w.append(flush2, err), "the second flush appends: " + err);

        kl::ReplayResult rr = kl::replay(path, id, err);
        check(rr.error.empty(), "replay succeeds: " + rr.error);
        check(!rr.torn, "the log is not torn");
        check(rr.header.model == id.model && rr.header.config == id.config, "replay binds identity");
        check(rr.complete_pages == 1, "two page flushes -> complete_pages 1");
        check(rr.tokens == 8, "2 pages * 4 cells = 8 tokens");
        check(rr.records.size() == 8, "8 records (2 pages * 4 layers)");
        // the last record per (layer,page) wins: layer 0 page 1 has the p1 payload
        bool found_p1 = false;
        for (const auto& r : rr.records)
            if (r.layer == 0 && r.page_idx == 1 && r.payload == "k0v0s0p1") found_p1 = true;
        check(found_p1, "the later page-1 record for layer 0 is present");
        std::remove(path.c_str());
    }

    // 3. latest-wins supersede: a later record for the same (layer,page) replaces the earlier one
    {
        const std::string path = tmp_path("kvlog_test2.kvlog");
        std::remove(path.c_str());
        kl::LogWriter w(path, id, 12, 4, 5);
        std::string err;
        w.open(err);
        w.append({rec(0, 0, 4, "old")}, err);
        w.append({rec(0, 0, 4, "new")}, err);   // same layer+page, later -> supersedes
        kl::ReplayResult rr = kl::replay(path, id, err);
        check(rr.error.empty(), "replay succeeds: " + rr.error);
        check(rr.records.size() == 1, "the superseded record is gone (one record for layer 0 page 0)");
        check(rr.records[0].payload == "new", "the later record wins");
        std::remove(path.c_str());
    }

    // 4. a torn write leaves the log valid up to the last good record
    {
        const std::string path = tmp_path("kvlog_test3.kvlog");
        std::remove(path.c_str());
        kl::LogWriter w(path, id, 12, 4, 5);
        std::string err;
        w.open(err);
        w.append({rec(0, 0, 4, "good0"), rec(1, 0, 4, "good1")}, err);
        // append a good page-1 record, then a torn (truncated) one
        w.append({rec(0, 1, 4, "good2")}, err);
        // simulate a torn write: append a partial record header (truncated payload)
        {
            std::string torn = kl::record_bytes(rec(0, 2, 4, "tornpayload"));
            torn.resize(torn.size() - 5);   // cut the payload short -> CRC/len mismatch
            FILE* f = std::fopen(path.c_str(), "ab");
            std::fwrite(torn.data(), 1, torn.size(), f);
            std::fclose(f);
        }
        kl::ReplayResult rr = kl::replay(path, id, err);
        check(rr.torn, "the torn record is detected");
        check(!rr.error.empty(), "replay reports the tear");
        // valid up to the last good record: pages 0 and 1 are good, page 2 is torn
        check(rr.complete_pages == 1, "valid up to page 1 (page 2 torn)");
        check(rr.tokens == 8, "2 good pages * 4 = 8 tokens");
        std::remove(path.c_str());
    }

    // 5. CRC detects corruption of a record's payload
    {
        const std::string path = tmp_path("kvlog_test4.kvlog");
        std::remove(path.c_str());
        kl::LogWriter w(path, id, 12, 4, 5);
        std::string err;
        w.open(err);
        w.append({rec(0, 0, 4, "payload")}, err);
        // flip a bit in the payload (after the 24-byte record header)
        {
            FILE* f = std::fopen(path.c_str(), "r+b");
            std::fseek(f, kl::kHeader + 24 + 1, SEEK_SET);
            char c;
            std::fread(&c, 1, 1, f);
            c ^= 0x01;
            std::fseek(f, kl::kHeader + 24 + 1, SEEK_SET);
            std::fwrite(&c, 1, 1, f);
            std::fclose(f);
        }
        kl::ReplayResult rr = kl::replay(path, id, err);
        check(rr.torn, "the corrupted record fails its CRC");
        check(rr.complete_pages == 0, "no good page after corruption");
        std::remove(path.c_str());
    }

    // 6. identity binding: a log of another identity is not replayed
    {
        const std::string path = tmp_path("kvlog_test5.kvlog");
        std::remove(path.c_str());
        kl::LogWriter w(path, id, 12, 4, 5);
        std::string err;
        w.open(err);
        w.append({rec(0, 0, 4, "x")}, err);
        const SessionFileIdentity other{0xCCCCCCCC, 0xDDDDDDDD};
        kl::ReplayResult rr = kl::replay(path, other, err);
        check(!rr.error.empty(), "a log of another identity is rejected");
        std::remove(path.c_str());
    }

    // 7. the resumable load round-trips: write pages, load them, the token count and the layers come back
    {
        const std::string path = tmp_path("kvlog_test6.kvlog");
        std::remove(path.c_str());
        const kl::KvGeometry geo;   // INT8, n_head_kv 2, head_dim 256, idx_dim 128
        // the five part sizes of one 4-cell page (k, v, k_scale, v_scale, pooled)
        size_t parts[5];
        kl::page_part_sizes(geo, 4, parts);
        const size_t payload_sz = parts[0] + parts[1] + parts[2] + parts[3] + parts[4];
        std::string payload(payload_sz, '\0');
        // mark each part with a distinct byte so the split can be verified
        size_t po = 0;
        for (int i = 0; i < 5; ++i) { std::fill(payload.begin() + po, payload.begin() + po + parts[i], uint8_t('A' + i)); po += parts[i]; }
        kl::LogWriter w(path, id, 3, 4, 5);   // 3 layers, page 4 cells
        std::string err;
        w.open(err);
        // two page flushes: page 0 and page 1, three layers each
        w.append({rec(0, 0, 4, payload), rec(1, 0, 4, payload), rec(2, 0, 4, payload)}, err);
        w.append({rec(0, 1, 4, payload), rec(1, 1, 4, payload), rec(2, 1, 4, payload)}, err);
        kl::KvLogLoadState st;
        SavedConversation out;
        check(kl::kv_log_load_resume(path, id, st, out, err, geo), "the resumable load succeeds: " + err);
        check(st.complete, "the load is complete");
        check(st.replayed.tokens == 8, "2 pages * 4 cells = 8 tokens");
        check(out.kv.size() == 3, "3 layers in the image");
        check(out.kv[0].cells == 8, "layer 0 has 8 cells (2 pages)");
        // the parts are split: k has 2 pages * parts[0], v same, scales same, pooled same
        check(out.kv[0].k.size() == 2 * parts[0], "k holds 2 pages of K");
        check(out.kv[0].v.size() == 2 * parts[1], "v holds 2 pages of V");
        check(out.kv[0].k_scale.size() == 2 * parts[2], "k_scale holds 2 pages of scales");
        check(out.kv[0].pooled.size() == 2 * parts[4], "pooled holds 2 pages of indexer rows");
        // the part bytes are distinct (the split put each part in its own buffer): k starts with 'A'
        bool k_is_A = false;
        out.kv[0].k.visit(0, 1, [&](uint8_t* p, size_t, size_t) { k_is_A = (*p == 'A'); return true; });
        check(k_is_A, "the k buffer holds the K part");
        std::remove(path.c_str());
    }

    std::printf("kv_log_test: %d checks passed\n", checks);
    return 0;
}
