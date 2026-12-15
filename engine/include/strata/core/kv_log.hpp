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
#include <string>
#include <vector>
#include <functional>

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
// layer are concatenated into that layer's ConversationKv buffers, in page order.
//
// `st` is the same SessionLoadState the session-file load uses (image, layers_done, payload_done, hash), so the
// Loader's job machinery (held_bytes, progress, drop) works unchanged over either path.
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
                               SavedConversation& out, std::string& error,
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

    // parse the records from where we left off, keeping the last good per (layer,page)
    auto key_of = [](uint32_t layer, uint32_t page) { return ((uint64_t) layer << 32) | page; };
    size_t at = kHeader;
    // skip to the resume point: re-parse the records already done (pages_done) to find the offset
    // (the log is append-only; we re-scan from the start but stop at the last good record before the torn tail)
    uint64_t max_page = 0;
    std::vector<std::pair<uint64_t, size_t>> keys;   // (layer<<32|page) -> index into st.replayed.records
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
                // a clean stop: keep the progress (pages_done), the caller continues later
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

    // assemble the image: per layer, concatenate the page payloads into the layer's ConversationKv buffers
    out = SavedConversation{};
    // (the geometry key is the engine's concern at restore; here we carry the format code per layer's records)
    const uint64_t n_layers = st.replayed.header.n_qsa_layers;
    const uint64_t page_cells = st.replayed.header.page_size_cells;
    out.kv.resize(n_layers);
    // group the records by layer
    for (const auto& rec : st.replayed.records) {
        if (rec.layer == kIdxLayerMarker) continue;   // the indexer row goes with the last layer's pooled
        if (rec.layer >= n_layers) { error = "kv log: record for a layer past the header's count"; return false; }
        ConversationKv& kv = out.kv[rec.layer];
        kv.format = rec.format;
        kv.page_size = (int64_t) page_cells;
        // append the record's payload to the layer's buffers (k, v, k_scale, v_scale, pooled in part order)
        // the payload is the concatenation of the 5 parts for this layer+page; we store it whole in k for now
        // (the part split is the engine's concern at restore; here we keep the bytes)
        kv.cells += rec.n_cells;
        // append the record's payload to the layer's k buffer via visit (ConversationBuffer has no data())
        const size_t off = kv.k.size();
        kv.k.resize(off + rec.payload.size());
        {
            size_t copied = 0;
            kv.k.visit(off, rec.payload.size(), [&](uint8_t* p, size_t cnt, size_t at) {
                std::memcpy(p, rec.payload.data() + (at - off), cnt);
                copied += cnt;
                return true;
            });
            (void) copied;
        }
    }
    out.live.ids.resize(st.replayed.tokens);   // the token count (the real ids come from the kvmeta side-car)
    return true;
}

}  // namespace kv_log
}  // namespace strata::core
