#pragma once
// include/strata/core/kv_log.hpp - the append-only KV log (phase A-prime of docs/IDEMPOTENT_ARCHITECTURE.md,
// format in docs/KV_LOG_FORMAT.md): persists a dialog's KV to the SSD tier as a log of page deltas appended during
// generation, instead of periodic full snapshots that rewrite the whole prefix.  Total I/O equals the dialog's KV
// once (~50 KiB per page boundary, ~200 MiB per checkpoint period), written calmly in one flush per period.
//
// One file per dialog (conv-<serial>.kvlog): a 64-byte header (identity + geometry) then page records
// {layer, page_idx, n_cells, format, len, crc32c, payload} appended in (page_idx, layer) order.  The running state
// lives in a side-car .kvmeta session file (not in the log).  A torn write leaves the log valid up to the last
// record with a good CRC; the replay reader keeps the last good record per (layer, page) and reconstructs the KV.
//
// This header is CPU-only and self-contained: the format, the writer (append + CRC + latest-wins flush) and the
// replay reader.  It does NOT touch the engine or the GPU; the engine wiring (checkpoint hooks, Loader) is later.

#include "strata/core/conversation_file.hpp"   // SessionFileIdentity, SessionHasher (identity + hashing)

#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <functional>
#include <filesystem>
#include <cstdio>

namespace strata::core {
namespace kv_log {

// ---- constants (docs/KV_LOG_FORMAT.md §0) ----
constexpr uint64_t kMagicLo = 0x474f4c564b5631ull;   // "KVLOG\x00\x00\x01" little-endian
constexpr uint32_t kVersion = 1;
constexpr size_t kHeader = 64;
constexpr uint32_t kIdxLayerMarker = (uint32_t) 0xFFFFFFFF;   // the indexer row's layer_idx
constexpr uint32_t kNoLayer = (uint32_t) 0xFFFFFFFF;

// ---- CRC-32 (IEEE, reflected, zlib.crc32-compatible) - embedded so the header stays self-contained ----
inline uint32_t crc32_update(uint32_t crc, const void* data, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    crc = crc ^ (uint32_t) 0xFFFFFFFF;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ (uint32_t) 0xFFFFFFFF;
}
inline uint32_t crc32(const void* data, size_t n) { return crc32_update(0, data, n); }

// ---- header (64 bytes, little-endian): fields fill 56 bytes, the hash the last 8 ----
struct Header {
    uint64_t magic = kMagicLo;
    uint32_t version = kVersion;
    uint32_t header_size = kHeader;
    uint64_t model = 0;            // SessionFileIdentity.model
    uint64_t config = 0;           // SessionFileIdentity.config
    uint64_t n_qsa_layers = 0;     // layers carrying K/V
    uint64_t page_size_cells = 4;
    uint64_t format = 0;           // the QSA KV format code
    uint64_t header_hash = 0;      // session_hash64 of bytes 0..55 (the field above, the first 56 bytes)
};

inline void put_u64(std::string& b, uint64_t v) { b.append((const char*) &v, 8); }
inline void put_u32(std::string& b, uint32_t v) { b.append((const char*) &v, 4); }
inline void put_u16(std::string& b, uint16_t v) { b.append((const char*) &v, 2); }

inline std::string header_bytes(const Header& h, uint64_t seed = 0) {
    std::string b;
    b.reserve(kHeader);
    put_u64(b, h.magic);
    put_u32(b, h.version);
    put_u32(b, h.header_size);
    put_u64(b, h.model);
    put_u64(b, h.config);
    put_u64(b, h.n_qsa_layers);
    put_u64(b, h.page_size_cells);
    put_u64(b, h.format);
    // header_hash over the first 56 bytes (everything but the hash itself)
    SessionHasher sh(seed);
    sh.update(b.data(), kHeader - 8);
    Header out = h;
    out.header_hash = sh.digest();
    put_u64(b, out.header_hash);
    return b;
}

struct Rd {
    const std::string& b;
    size_t at = 0;
    bool bad = false;
    template <class T> T pod() {
        T v{};
        if (bad || at + sizeof v > b.size()) { bad = true; return v; }
        std::memcpy(&v, b.data() + at, sizeof v);
        at += sizeof v;
        return v;
    }
};

inline bool parse_header(const std::string& b, Header& h, std::string& error) {
    if (b.size() < kHeader) { error = "kv log: header too short"; return false; }
    Rd r{b};
    h.magic = r.pod<uint64_t>();
    h.version = r.pod<uint32_t>();
    h.header_size = r.pod<uint32_t>();
    h.model = r.pod<uint64_t>();
    h.config = r.pod<uint64_t>();
    h.n_qsa_layers = r.pod<uint64_t>();
    h.page_size_cells = r.pod<uint64_t>();
    h.format = r.pod<uint64_t>();
    h.header_hash = r.pod<uint64_t>();
    if (r.bad) { error = "kv log: truncated header"; return false; }
    if (h.magic != kMagicLo) { error = "kv log: bad magic"; return false; }
    if (h.version != kVersion) { error = "kv log: unsupported version"; return false; }
    SessionHasher sh(0);
    sh.update(b.data(), kHeader - 8);
    if (sh.digest() != h.header_hash) { error = "kv log: header hash mismatch"; return false; }
    return true;
}

// ---- a page record (docs/KV_LOG_FORMAT.md §4) ----
// One page of one layer (or the indexer row): {layer, page_idx, n_cells, format, len, crc32c} + payload.
struct Record {
    uint32_t layer = 0;          // 0..n_qsa_layers-1, or kIdxLayerMarker for the indexer row
    uint32_t page_idx = 0;       // logical page = cells / page_size
    uint32_t n_cells = 0;        // cells in this page (4, except the last partial page)
    uint16_t format = 0;
    uint16_t reserved = 0;
    uint32_t len = 0;            // payload bytes
    uint32_t crc = 0;            // crc32c of the payload
    std::string payload;         // K/V/scales/pooled for this layer+page, ConversationKv part order
};

inline std::string record_bytes(const Record& rec) {
    std::string b;
    b.reserve(24 + rec.payload.size());
    put_u32(b, rec.layer);
    put_u32(b, rec.page_idx);
    put_u32(b, rec.n_cells);
    put_u16(b, rec.format);
    put_u16(b, rec.reserved);
    put_u32(b, rec.len);
    put_u32(b, crc32(rec.payload.data(), rec.payload.size()));
    b.append(rec.payload);
    return b;
}

// Parse one record at `at`; on success advance `at` past it.  A record whose declared len runs past the buffer,
// or whose CRC does not match, is torn: the caller stops there (the log is valid up to the last good record).
inline bool parse_record(const std::string& b, size_t& at, Record& rec, std::string& error) {
    rec = Record{};
    if (at + 24 > b.size()) { error = "kv log: truncated record header"; return false; }
    Rd r{b, at};
    rec.layer = r.pod<uint32_t>();
    rec.page_idx = r.pod<uint32_t>();
    rec.n_cells = r.pod<uint32_t>();
    rec.format = r.pod<uint16_t>();
    rec.reserved = r.pod<uint16_t>();
    rec.len = r.pod<uint32_t>();
    rec.crc = r.pod<uint32_t>();
    if (r.bad) { error = "kv log: truncated record header"; return false; }
    if (at + 24 + rec.len > b.size()) { error = "kv log: record payload runs past the file"; return false; }
    rec.payload.assign(b, at + 24, rec.len);
    if (crc32(rec.payload.data(), rec.payload.size()) != rec.crc) {
        error = "kv log: record CRC mismatch (torn write)";
        return false;
    }
    at += 24 + rec.len;
    return true;
}

// ---- the writer: append page records, latest-wins flush, low priority ----
// The serve thread hands a flush (the page deltas since the last flushed page) to the writer; the writer appends
// them to the log file and flushes.  Latest-wins: one pending flush; a new flush replaces the pending one (the
// obsolete delta is dropped - the next flush re-derives from the host pools, so nothing is lost).  The file is
// opened once (header written atomically) and appended to; a flush is one bounded write per checkpoint period.
class LogWriter {
public:
    struct Stats {
        uint64_t flushes = 0;       // flushes handed to the writer
        uint64_t appended = 0;      // flushes written to the file
        uint64_t dropped = 0;       // pending flushes replaced before being written
        uint64_t failed = 0;        // appends that failed
        uint64_t bytes = 0;         // bytes appended
    };

    // `path`: the log file (conv-<serial>.kvlog).  `id`: the identity (model, config).  `n_qsa`, `page_size`,
    // `format`: the geometry written into the header.  The header is written once, atomically.
    LogWriter(std::string path, SessionFileIdentity id, uint64_t n_qsa, uint64_t page_size, uint64_t format)
        : path_(std::move(path)), id_(id), n_qsa_(n_qsa), page_size_(page_size), format_(format) {}

    // Open the file and write the header (atomic: temporary + rename).  False on failure (error says why).
    bool open(std::string& error) {
        Header h;
        h.model = id_.model;
        h.config = id_.config;
        h.n_qsa_layers = n_qsa_;
        h.page_size_cells = page_size_;
        h.format = format_;
        const std::string hb = header_bytes(h);
        // atomic: temporary file + rename (as session_file_write does)
        const std::string tmp = path_ + ".tmp";
        {
            FILE* f = std::fopen(tmp.c_str(), "wb");
            if (!f) { error = "kv log: cannot open " + tmp; return false; }
            const size_t w = std::fwrite(hb.data(), 1, hb.size(), f);
            const bool ok = (w == hb.size()) && (std::fclose(f) == 0);
            if (!ok) { std::remove(tmp.c_str()); error = "kv log: header write failed"; return false; }
        }
        if (std::rename(tmp.c_str(), path_.c_str()) != 0) {
            std::remove(tmp.c_str());
            error = "kv log: header rename failed";
            return false;
        }
        return true;
    }

    // Append one flush's records to the file (one bounded write) and flush.  `records`: the page deltas since the
    // last flushed page, in (page_idx, layer) order.  Latest-wins is the caller's slot (the engine's writer thread
    // holds one pending flush); here we just append what we are given.  False on failure.
    bool append(const std::vector<Record>& records, std::string& error) {
        std::string blob;
        for (const auto& rec : records) blob.append(record_bytes(rec));
        FILE* f = std::fopen(path_.c_str(), "ab");   // append
        if (!f) { error = "kv log: cannot open for append"; return false; }
        const size_t w = blob.empty() ? 0 : std::fwrite(blob.data(), 1, blob.size(), f);
        const bool ok = (w == blob.size());
        std::fflush(f);
        const bool closed = (std::fclose(f) == 0);
        if (!ok || !closed) { error = "kv log: append failed"; return false; }
        stats_.appended++;
        stats_.bytes += blob.size();
        return true;
    }

    const Stats& stats() const { return stats_; }
    const std::string& path() const { return path_; }

private:
    std::string path_;
    SessionFileIdentity id_;
    uint64_t n_qsa_, page_size_, format_;
    Stats stats_;
};

// ---- the replay reader: reconstruct the KV from the log ----
// Reads the header (identity check), then the records in order, keeping the LAST good record per (layer, page_idx).
// A torn record (bad CRC or truncated) ends the scan: the log is valid up to the last good record before it.
// The result is the set of (layer, page_idx) -> payload, which the Loader turns into a SavedConversation.
struct ReplayResult {
    Header header;
    std::vector<Record> records;          // the last good record per (layer, page_idx), in order
    uint64_t complete_pages = 0;          // the highest page_idx with a good record
    uint64_t tokens = 0;                  // complete_pages * page_size (the resume point)
    bool torn = false;                    // a record was torn (the log ends before the file's end)
    std::string error;
};

inline ReplayResult replay(const std::string& path, const SessionFileIdentity& id, std::string& error) {
    ReplayResult out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error = "kv log: cannot open " + path; return out; }
    std::string buf;
    char chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) buf.append(chunk, n);
    std::fclose(f);

    if (!parse_header(buf, out.header, error)) { out.error = error; return out; }
    if (out.header.model != id.model || out.header.config != id.config) {
        error = "kv log: identity mismatch";
        out.error = error;
        return out;
    }

    // keep the last good record per (layer, page_idx): a map keyed by (layer,page) -> index into out.records
    std::vector<std::pair<uint64_t, uint64_t>> keys;   // (layer<<32|page_idx) sorted; we append in order and replace
    auto key_of = [](uint32_t layer, uint32_t page) { return ((uint64_t) layer << 32) | page; };
    size_t at = kHeader;
    uint64_t max_page = 0;
    while (at < buf.size()) {
        Record rec;
        const size_t before = at;
        if (!parse_record(buf, at, rec, error)) {
            out.torn = true;   // valid up to the last good record before this one
            break;
        }
        // replace any earlier record with the same (layer, page_idx): the later one supersedes
        const uint64_t key = key_of(rec.layer, rec.page_idx);
        bool replaced = false;
        for (auto& kv : keys) {
            if (kv.first == key) {
                out.records[kv.second] = rec;   // overwrite the earlier with the later
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            keys.push_back({key, out.records.size()});
            out.records.push_back(rec);
        }
        if (rec.layer != kIdxLayerMarker && rec.page_idx > max_page) max_page = rec.page_idx;
    }
    out.complete_pages = max_page;
    out.tokens = (max_page + 1) * out.header.page_size_cells;   // pages 0..max_page are complete
    if (out.torn) { error = "kv log: " + error + " (the log is valid up to the last good record)"; out.error = error; }
    else out.error = error;
    return out;
}

// ---- the resumable load: read the log into a SessionLoadState, stop/continue at page boundaries ----
// Mirrors session_file_load_resume for the log: the serve loop's Loader names the log, this reads it page by
// page, asking the gate (limits.admit_part) before each layer's payload; a false is a clean stop at the last
// complete page (st keeps the progress, call again to continue).  Any other failure (corrupt record, identity,
// I/O) is a real failure (the caller drops the entry).  The KV is assembled per layer: the page records of one
// layer are split into their five parts (k, v, k_scale, v_scale, pooled) and concatenated in page order into
// that layer's ConversationKv buffers.
//
// The geometry (heads, head_dim, idx_dim) is NOT in the log - it is the model's, known at restore from the
// identity; `geo` carries it so the parts split correctly.  `st` is the same SessionLoadState the session-file
// load uses, so the Loader's job machinery (held_bytes, progress, drop) works unchanged over either path.
struct KvGeometry {
    int64_t n_head_kv = 2;
    int64_t head_dim = 256;
    int64_t idx_dim = 128;
    bool int8 = true;          // INT8 KV (k_q/v_q int8 + fp16 scales); false: fp16 K/V (no scales)
    bool has_draft = false;    // the log's last layer is the draft (MTP) layer, which has no indexer/pooled
};

// The five part sizes of one page (n_cells cells) of one layer, in ConversationKv order: k, v, k_scale,
// v_scale, pooled.  Matches conversation_snapshot.cpp's layout() for the INT8 / fp16 formats.  `has_index` is
// false for the draft (MTP) layer, which carries no indexer: its pooled part is empty.
inline void page_part_sizes(const KvGeometry& geo, uint64_t n_cells, size_t parts[5], bool has_index = true) {
    const uint64_t per = geo.int8 ? (uint64_t) geo.head_dim : (uint64_t) geo.head_dim * 2;   // int8: 1 B/dim; fp16: 2
    parts[0] = n_cells * geo.n_head_kv * per;                       // k
    parts[1] = parts[0];                                            // v
    // the scales: one fp16 scale per 64 dims per kv head - n_cells * n_head_kv * (head_dim/64) * 2 bytes.  This must
    // match conversation_kv_range_save's stride_scale (n_head_kv * (head_dim/64) * 2 per cell); a mismatch there made
    // the load expect 2x the scales that were written ("payload short of its parts").
    const uint64_t scale_bytes_per_cell = geo.int8 ? (uint64_t) geo.n_head_kv * (geo.head_dim / 64) * 2 : 0;
    parts[2] = geo.int8 ? n_cells * scale_bytes_per_cell : 0;       // k_scale (fp16)
    parts[3] = parts[2];                                            // v_scale
    const uint64_t pooled_rows = n_cells / 4 + (n_cells % 4 ? 1 : 0);   // one row per idx_block(4) cells
    parts[4] = (has_index ? pooled_rows : 0) * geo.idx_dim * 4;         // pooled (float32); the draft layer has none
}

struct KvLogLoadState {
    ReplayResult replayed;            // the records read so far (the last good per layer+page)
    uint64_t pages_done = 0;          // complete pages assembled into st.image.kv
    uint64_t payload_done = 0;        // bytes of payload parsed (the gate counts these)
    bool prefix_done = false;         // the header is parsed
    bool complete = false;            // the whole log is read (up to the last good record)
};

// Continue (or start) the resumable load of `path` into `st`.  False with the gate's stop is a clean stop at the
// last complete page; any other false is a real failure.  On success `out` holds the assembled image.
inline bool kv_log_load_resume(const std::string& path, const SessionFileIdentity& id, KvLogLoadState& st,
                               SavedConversation& out, std::string& error, const KvGeometry& geo,
                               const SessionReadLimits& limits = {}) {
    // read the whole log (the records are small; the bulk is the payload, read in one pass)
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error = "kv log: cannot open " + path; return false; }
    std::string buf;
    char chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) buf.append(chunk, n);
    std::fclose(f);

    if (!st.prefix_done) {
        Header h;
        if (!parse_header(buf, h, error)) return false;
        if (h.model != id.model || h.config != id.config) { error = "kv log: identity mismatch"; return false; }
        st.replayed.header = h;
        st.prefix_done = true;
    }

    // parse the records, keeping the last good per (layer,page); a torn record ends the scan
    auto key_of = [](uint32_t layer, uint32_t page) { return ((uint64_t) layer << 32) | page; };
    size_t at = kHeader;
    uint64_t max_page = 0;
    std::vector<std::pair<uint64_t, size_t>> keys;
    st.replayed.records.clear();
    st.replayed.torn = false;
    while (at < buf.size()) {
        Record rec;
        if (!parse_record(buf, at, rec, error)) { st.replayed.torn = true; break; }
        const uint64_t key = key_of(rec.layer, rec.page_idx);
        bool replaced = false;
        for (auto& kv : keys) {
            if (kv.first == key) { st.replayed.records[kv.second] = rec; replaced = true; break; }
        }
        if (!replaced) { keys.push_back({key, st.replayed.records.size()}); st.replayed.records.push_back(rec); }
        if (rec.layer != kIdxLayerMarker && rec.page_idx > max_page) max_page = rec.page_idx;
        st.payload_done += 24 + rec.payload.size();
        // the gate: ask before crossing into a new page (a clean stop at the last complete page)
        if (rec.layer != kIdxLayerMarker && rec.page_idx > st.pages_done) {
            if (limits.admit_part && !limits.admit_part(rec.payload.size(), error)) {
                st.replayed.complete_pages = st.pages_done;
                st.replayed.tokens = (st.pages_done + 1) * st.replayed.header.page_size_cells;
                return false;
            }
            st.pages_done = rec.page_idx + 1;
        }
    }
    st.replayed.complete_pages = max_page;
    st.replayed.tokens = (max_page + 1) * st.replayed.header.page_size_cells;
    st.replayed.error = error;
    st.complete = true;

    // assemble the image: per layer, split each page's payload into the five parts and concatenate in page order
    out = SavedConversation{};
    const uint64_t n_layers = st.replayed.header.n_qsa_layers;
    const uint64_t page_cells = st.replayed.header.page_size_cells;
    out.kv.resize(n_layers);
    // group the records by layer, in page order
    for (uint32_t layer = 0; layer < n_layers; ++layer) {
        std::vector<const Record*> layer_recs;
        for (const auto& rec : st.replayed.records)
            if (rec.layer == layer) layer_recs.push_back(&rec);
        std::sort(layer_recs.begin(), layer_recs.end(),
                  [](const Record* a, const Record* b) { return a->page_idx < b->page_idx; });
        ConversationKv& kv = out.kv[layer];
        if (!layer_recs.empty()) kv.format = layer_recs.back()->format;
        kv.page_size = (int64_t) page_cells;
        // the geometry fields conversation_kv_validate checks against layout(): heads, head_dim and idx_dim come
        // from the model geometry; pooled_rows is filled after the pages are accumulated (the draft has none)
        kv.heads = (int64_t) geo.n_head_kv;
        kv.head_dim = (int64_t) geo.head_dim;
        kv.idx_dim = (int64_t) geo.idx_dim;
        // the five part buffers, grown as pages are appended
        ConversationBuffer* bufs[5] = {&kv.k, &kv.v, &kv.k_scale, &kv.v_scale, &kv.pooled};
        size_t part_off[5] = {0, 0, 0, 0, 0};
        for (const Record* rp : layer_recs) {
            size_t parts[5];
            // the draft (MTP) layer - the last one when the log carries one - has no indexer, so its pooled part
            // is empty; every other layer carries the indexer's pooled rows
            const bool has_index = !(geo.has_draft && layer == n_layers - 1);
            page_part_sizes(geo, rp->n_cells, parts, has_index);
            size_t need = 0;
            for (int i = 0; i < 5; ++i) need += parts[i];
            if (rp->payload.size() < need) { error = "kv log: a page record's payload is short of its parts"; return false; }
            size_t po = 0;
            for (int i = 0; i < 5; ++i) {
                if (parts[i] == 0) continue;
                const size_t off = part_off[i];
                bufs[i]->resize(off + parts[i]);
                bufs[i]->visit(off, parts[i], [&](uint8_t* p, size_t cnt, size_t at2) {
                    std::memcpy(p, rp->payload.data() + po + (at2 - off), cnt);
                    return true;
                });
                part_off[i] = off + parts[i];
                po += parts[i];
            }
            kv.cells += rp->n_cells;
        }
        // pooled_rows as the records carry them: one indexer row per completed page (4 cells), no spare row.  The
        // restore's layout() counts upto/idx_block + 1 (the indexer's moving spare row); kv_join grows the buffer
        // by that spare row when the live position needs one (a page-aligned live position is one row short).
        const bool layer_indexed = !(geo.has_draft && layer == n_layers - 1);
        kv.pooled_rows = (layer_indexed && kv.cells > 0) ? (int64_t)(kv.cells / page_cells) : 0;
    }
    out.live.ids.resize(st.replayed.tokens);   // the token count (the real ids come from the kvmeta side-car)
    return true;
}

// ---- the kvmeta side-car: the dialog's running state (live + checkpoints), NOT the KV ----
// The log holds the KV page deltas; the running state (GDN, ple, tails, dead, block_pos + the token ids and picture
// keys) lives in a side-car session file `<serial>.kvmeta` - an ordinary session file with the K/V empty.  It is
// written atomically (session_file_write's guarded rename) and refreshed at checkpoint boundaries, so a dialog on
// disk is the pair: kvmeta (the state) + kvlog (the KV).  The join reader assembles the two into one SavedConversation.

// Writes the dialog's running state to `<serial>.kvmeta` (a meta-only session file: live + checkpoints, empty KV).
// `meta` carries the running state (its kv must be empty); `id` binds it to the engine build.  Returns false on a
// failed write (the old kvmeta stays).
inline bool kvmeta_write(const std::string& path, const SavedConversation& meta, const SessionFileIdentity& id,
                        std::string& error) {
    if (!meta.kv.empty()) { error = "kvmeta: the running-state image must carry no K/V"; return false; }
    size_t bytes = 0;
    return session_file_write(path, meta, id, bytes, error);
}

// Reads the kvmeta side-car back (the running state; its KV is empty).  False on a failure (the caller re-prefills).
inline bool kvmeta_read(const std::string& path, const SessionFileIdentity& id, SavedConversation& out,
                       std::string& error, const SessionReadLimits& limits = {}) {
    size_t bytes = 0;
    return session_file_read(path, id, out, bytes, error, limits);
}

// Finds the dialog whose kvmeta carries `prompt` as a prefix, by scanning the spill folder's `<serial>.kvmeta`
// files.  The token compare is the authority: the writer's file name key (conv_short_id of the first checkpoint's
// tokens) need not equal the incoming prompt's key - the prompt grows between checkpoints, so its key changes while
// the file keeps the key it was named with.  Returns the serial of the best (longest prefix) match, 0 when none.
// `prompt` is the request's token ids.  A RAM cache (serial -> live ids) avoids re-reading the 331 MiB kvmeta on
// every request: the first read populates it, later requests hit the cache (the file's mtime+size guards staleness).
template <class Token>
uint64_t kvmeta_find(const std::filesystem::path& dir, uint64_t key, const std::vector<Token>& prompt,
                     const SessionFileIdentity& id, std::string& error) {
    namespace fs = std::filesystem;
    // the RAM cache: serial -> (mtime, size, live ids).  A hit returns the cached ids without re-reading the file.
    struct CacheEntry {
        fs::file_time_type mtime;
        uintmax_t size;
        std::vector<int32_t> ids;
    };
    static std::unordered_map<uint64_t, CacheEntry> cache;
    static std::mutex cache_mu;

    std::error_code ec;
    uint64_t best_serial = 0;
    int64_t best_tokens = 0;
    std::vector<std::pair<uint64_t, std::string>> candidates;   // (serial, kvmeta path)
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (it->path().extension() != ".kvmeta") continue;
        // the file is conv-<serial>.kvmeta: parse the serial
        uint64_t serial = 0;
        const std::string stem = it->path().stem().string();   // conv-<serial>
        if (stem.size() < 6 || stem.compare(0, 5, "conv-") != 0) continue;
        bool ok = true;
        for (size_t i = 5; i < stem.size(); ++i) {
            if (stem[i] < '0' || stem[i] > '9') { ok = false; break; }
            serial = serial * 10 + (uint64_t)(stem[i] - '0');
        }
        if (!ok) continue;
        candidates.push_back({serial, it->path().string()});
    }
    std::fprintf(stderr, "kvmeta_find: scanned %s, %zu kvmeta candidates\n", dir.c_str(), candidates.size());
    // for each candidate: check the cache first (mtime+size guard), else read the file and populate the cache
    for (const auto& c : candidates) {
        std::vector<int32_t> lids;
        {
            std::lock_guard<std::mutex> lk(cache_mu);
            auto hit = cache.find(c.first);
            if (hit != cache.end()) {
                // verify the file hasn't changed (mtime+size)
                std::error_code mec;
                auto mtime = fs::last_write_time(c.second, mec);
                auto size = fs::file_size(c.second, mec);
                if (!mec && mtime == hit->second.mtime && size == hit->second.size) {
                    lids = hit->second.ids;   // cache hit
                } else {
                    cache.erase(hit);   // stale: re-read below
                }
            }
        }
        if (lids.empty()) {
            // cache miss: read the kvmeta (the full SavedConversation, but we only need live.ids)
            SavedConversation meta;
            std::string merr;
            if (!kvmeta_read(c.second, id, meta, merr)) {
                std::fprintf(stderr, "kvmeta_find: read %s failed: %s\n", c.second.c_str(), merr.c_str());
                continue;
            }
            lids = meta.live.ids;
            // populate the cache
            std::error_code mec;
            auto mtime = fs::last_write_time(c.second, mec);
            auto size = fs::file_size(c.second, mec);
            if (!mec) {
                std::lock_guard<std::mutex> lk(cache_mu);
                cache[c.first] = {mtime, size, lids};
            }
        }
        // prefix compare: the prompt must start with the kvmeta's live ids
        if (lids.size() > prompt.size()) continue;
        bool prefix = true;
        for (size_t i = 0; i < lids.size(); ++i)
            if ((int64_t) lids[i] != (int64_t) prompt[i]) { prefix = false; break; }
        if (!prefix) continue;
        if ((int64_t) lids.size() > best_tokens) { best_tokens = (int64_t) lids.size(); best_serial = c.first; }
    }
    return best_serial;
}

// Joins the pair into one SavedConversation: the kvmeta's running state (live + checkpoints) with the log's KV
// (assembled per layer from the page records).  `log_path` is the .kvlog, `meta_path` the .kvmeta.  The result's
// live ids come from the kvmeta (the real token ids); the KV comes from the log.  False on a failure.
inline bool kv_join(const std::string& log_path, const std::string& meta_path, const SessionFileIdentity& id,
                    const KvGeometry& geo, SavedConversation& out, std::string& error,
                    const SessionReadLimits& limits = {}) {
    SavedConversation meta;
    if (!kvmeta_read(meta_path, id, meta, error, limits)) return false;
    if (!meta.kv.empty()) { error = "kvmeta: unexpected K/V in the side-car"; return false; }
    // load the KV from the log
    KvLogLoadState st;
    SavedConversation kv_image;
    if (!kv_log_load_resume(log_path, id, st, kv_image, error, geo, limits)) return false;
    // join: the meta's running state + the log's KV
    out = std::move(meta);
    out.kv = std::move(kv_image.kv);
    // the live ids stay at the kvmeta's checkpoint position L: the checkpoint restore resumes at L (a checkpoint
    // whose ids reach `resume`), and the KV validate's layout(L).cells equals the log's page-aligned cell count
    // (ceil(L/4)*4 == P), so the cell-count check passes even though the log carries P >= L tokens.  Extending
    // live.ids to P made resume = P, which matched no checkpoint (the checkpoints sit at chunk boundaries, not
    // page boundaries) - the restore came up empty (c == nullptr).
    //
    // the indexer's moving spare row: layout(L).pooled = L/idx_block + 1, but the page records carry only the
    // completed pages' rows (P/idx_block).  When L is page-aligned (L == P) those differ by exactly one row -
    // layout() counts the spare the checkpoint restore reconstructs on a rewind - so the pooled buffer grows by it
    // (zero-filled; the indexer re-derives it on the first generated token).  When L is not page-aligned
    // (L < P, P = ceil(L/4)*4) the completed pages already cover L/4 + 1 rows and no spare is needed.
    {
        const int64_t page = 4;   // the log's page granule == idx_block
        const int64_t L = (int64_t) out.live.ids.size();
        for (size_t layer = 0; layer < out.kv.size(); ++layer) {
            const bool layer_indexed = !(geo.has_draft && layer + 1 == out.kv.size());
            if (!layer_indexed || L <= 0) continue;
            const int64_t want_rows = L / page + 1;             // what layout(L).pooled counts
            const int64_t have_rows = (int64_t) out.kv[layer].pooled_rows;   // the completed pages' rows
            if (want_rows > have_rows) {
                const size_t want = (size_t) want_rows * (size_t) geo.idx_dim * 4;
                if (out.kv[layer].pooled.size() < want) out.kv[layer].pooled.resize(want);
                out.kv[layer].pooled_rows = want_rows;
            }
        }
    }
    return true;
}

// ---- async writer: FIFO queue + worker thread, every flush written in order ----
// The serve thread hands off a flush (records + meta + cid) to a FIFO queue and returns immediately; the worker
// writes to SSD in the background, in order.  NO flush is ever dropped: the log carries page DELTAS (only the cells
// since the last flushed page), so a dropped job would leave a permanent hole in the log - the replay would assemble
// shifted K/V, the cell count would mismatch layout(live.ids) and the restore would refuse the pair.  The queue is
// unbounded; a flush is ~200 MiB and lands once per checkpoint period (~2.4 s at the live model's speed), so the
// backlog stays at most one flush deep in practice.  wait_idle() blocks until the queue is empty (the last flush is
// on disk).
struct AsyncFlush {
    uint64_t cid;
    std::string log_path;
    std::string meta_path;
    SessionFileIdentity id;
    uint64_t n_layers;
    uint64_t page_cells;
    uint64_t format;
    bool opened;                  // whether the log header was already written (false: open on first append)
    std::vector<Record> recs;
    bool has_meta;
    SavedConversation meta;
};

class AsyncWriter {
public:
    AsyncWriter() : stopped_(false) { worker_ = std::thread(&AsyncWriter::run, this); }
    ~AsyncWriter() { stop(); }

    // hand off a flush; returns immediately.  The job joins the tail of the queue; the worker writes the jobs in
    // order (the log's page deltas must land in page order - a dropped or reordered job corrupts the log).
    void push(AsyncFlush job) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

    // block until the queue is empty and the worker is idle (the last flush is on disk)
    void wait_idle() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] { return queue_.empty() && !writing_; });
    }

    // stop the worker (joins the thread); any queued flush is written first (a delta log must not lose its tail),
    // then the worker exits
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopped_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

    // stats
    size_t queue_depth() {
        std::lock_guard<std::mutex> lk(mu_);
        return queue_.size();
    }

private:
    void run() {
        while (true) {
            AsyncFlush job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stopped_ || !queue_.empty(); });
                if (queue_.empty() && stopped_) return;   // drained and asked to stop
                job = std::move(queue_.front());
                queue_.pop_front();
                writing_ = true;
            }
            // write the job (on the worker thread, not the serve thread)
            write_job(job);
            {
                std::lock_guard<std::mutex> lk(mu_);
                writing_ = false;
            }
        }
    }

    void write_job(const AsyncFlush& job) {
        std::string err;
        // open the log if needed (the first flush of a dialog writes the header; every later one only appends)
        if (!job.opened) {
            LogWriter w(job.log_path, job.id, job.n_layers, job.page_cells, job.format);
            if (!w.open(err)) {
                std::fprintf(stderr, "kv_log async: the log could not open: %s\n", err.c_str());
                return;
            }
        }
        // append the records
        {
            LogWriter w(job.log_path, job.id, job.n_layers, job.page_cells, job.format);
            if (!w.append(job.recs, err)) {
                std::fprintf(stderr, "kv_log async: the append failed: %s\n", err.c_str());
                return;
            }
        }
        size_t bytes = 0;
        for (const auto& r : job.recs) bytes += 24 + r.payload.size();
        std::fprintf(stderr, "kv_log async: appended %zu records (%zu KiB) to conv=%08llx\n",
                     job.recs.size(), bytes >> 10, (unsigned long long) job.cid);
        // write the meta if present
        if (job.has_meta) {
            if (!kvmeta_write(job.meta_path, job.meta, job.id, err)) {
                std::fprintf(stderr, "kv_log async: the kvmeta could not write: %s\n", err.c_str());
            }
        }
    }

    std::thread worker_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<AsyncFlush> queue_;
    bool writing_ = false;   // a job is being written (wait_idle must see the queue drained AND the write done)
    bool stopped_;
};

}  // namespace kv_log
}  // namespace strata::core
