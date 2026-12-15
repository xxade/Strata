# Append-only KV log — format and design (phase A′ of docs/IDEMPOTENT_ARCHITECTURE.md)

Status: DESIGN, awaiting approval. No code yet.

Replaces the periodic full snapshots of phase A (docs/KV_STREAM_PLAN.md / the
current `--kv-stream-every` stream writer) with an append-only log of KV page
deltas: instead of rewriting the whole prefix at every checkpoint (~3 GiB of
redundant I/O for an 85k dialog), the engine appends only the NEW pages as they
are generated — ~50 KiB per page boundary, evenly, "calmly" — so the total I/O
equals the dialog's KV size once, not the sum of snapshots.

## 0. Measured constants (this build, q4_lite / Qwen4-35B-A3B, INT8 KV)

- n_layers = 48 trunk; qsa_interval = 4 → **n_qsa_layers = 12** QSA layers carry
  K/V (layers 3, 7, … 47); 36 GDN layers carry no KV.
- page_size = **4 cells** (= idx_block, qsa.hpp:119): the granule KV streaming
  keeps resident and the indexer pools one key per 4 cells.
- n_head_kv = 2, head_dim = 256, idx_dim = 128, INT8 KV (k_q/v_q int8, fp16
  scales, one scale per 64 dims).
- Per QSA layer per page (4 cells): k+v = 4×2×256 = 4096 B; scales =
  4×2×(256/64)×2 entries ×2 B = 128 B → **4224 B/layer/page**.
- Indexer pooled per page: 1 row (idx_block=4 cells) × idx_dim × 4 B = **512 B**.
- **One page record = 12×4224 + 512 = 51200 B = 50 KiB** (K/V + indexer; the
  running state is NOT in the log — see §3).
- A 16384-token checkpoint period = 4096 pages = **200 MiB of delta**; a full
  256k dialog = 65536 pages = **3.12 GiB** (the KV; + ~120 MiB fixed state ≈ the
  ~4 GiB snapshot).
- Snapshot formula (measured): ~120 MiB fixed + ~16.5 KiB/token; 256k ≈ 4.04 GiB.

## 1. File layout (`conv-<serial>.kvlog`, append-only)

```
offset  size  field
0       8     magic  "KVLOG\x00\x00\x01"  (8 bytes, version-tagged)
8       64    header (see §2)
72      ...   records[]: repeated page records (§4), each self-describing
...     var   trailer (optional, §5): final checkpoint-boundary marker
```

- The file is written by appending; it is NEVER rewritten in place. A writer that
  crashes leaves a valid prefix up to the last complete record (§4 CRC).
- One file per dialog (the SSD tier's serial, as today), in the spill folder.

## 2. Header (64 bytes, little-endian)

```
+0   u64  magic_lo/hi  (the "KVLOG" tag, version 1)
+8   u32  version = 1
+12  u32  header_size = 64
+16  u64  model      (SessionFileIdentity.model — the same fingerprint as the session file)
+24  u64  config     (SessionFileIdentity.config)
+32  u64  n_qsa_layers        (12; layers carrying K/V, for the replay reader)
+40  u64  page_size_cells = 4
+48  u64  format    (the QSA KV format code, as ConversationKv.format: int8/q4/hybrid + rotate/fp8 bits)
+56  u64  reserved[1] = 0
+--  u64  header_hash = session_hash64(bytes 0..55, seed 0)   (reuse SessionHasher)
```

The header is written once, atomically (temporary file + guarded rename, exactly
as session_file_write), so a log exists only once its header is complete. Identity
(model, config) binds the log to the engine build, as the session file's does —
a log of another fingerprint is never adopted (the spill folder's adoption rule).

## 3. What is NOT in the log

The running state (GDN, ple, tails, dead, block_pos — the ~120 MiB fixed part) is
NOT appended per page. It is written ONCE, in a small side-car `conv-<serial>.kvmeta`
session file (the existing format, meta only: `session_file_write(meta, ...)` with
empty KV), at the dialog's first stream and refreshed at checkpoint boundaries.
Rationale: the running state is small and fixed-size; appending it per page would
waste I/O and complicate the log. The replay reader joins the two files by serial.

So a dialog on disk = `conv-<serial>.kvmeta` (state, ~120 MiB, rewritten rarely)
+ `conv-<serial>.kvlog` (the KV page log, append-only, the bulk).

## 4. Page record (append-only, self-describing, CRC-guarded)

Each record appends ONE page of ONE layer (or the indexer row):

```
+0   u32  layer_idx     (0..n_qsa_layers-1, the QSA layer order; or 0xFFFF_FFFF for the indexer row)
+4   u32  page_idx      (logical page number = cells/4; pages are written in order)
+8   u32  n_cells       (cells in this page: 4, except possibly the last partial page)
+12  u16  format        (the KV format code, repeated per record so a torn tail is detectable)
+14  u16  reserved = 0
+16  u32  len           (bytes of payload that follow: the K/V/scales/pooled for this layer+page)
+20  u32  crc32c        (over the payload bytes; 0 disables — never used here)
+24  len  payload       (k, v, k_scale, v_scale, pooled for this layer+page, in ConversationKv part order)
```

- **Append point**: the writer appends a record when a page boundary is crossed
  (every `page_size`=4 new cells per layer) — i.e. every 4 generated tokens, the
  natural KV granule. Records for the 12 layers + indexer of one page boundary are
  appended together (a "page flush"), then the file is flushed at the checkpoint
  boundary (not per page — see §6).
- **CRC**: crc32c per record's payload. A torn write (crash mid-append) leaves the
  record's CRC wrong → the replay reader stops at the last record with a good CRC.
- **Order**: records are appended in (page_idx, layer_idx) order. The replay reader
  keeps the LAST record per (layer_idx, page_idx) — a later rewrite of a page (the
  partial last page being completed, or a rewind) supersedes the earlier one.

## 5. Trailer (optional)

After the last page flush of a checkpoint, an optional 16-byte trailer marker:
```
+0   u64  magic "KVCKPT\x00\x00\x00\x01"
+8   u64  checkpoint_tokens   (the token count this checkpoint resumes at)
```
The trailer is a HINT, not a requirement: the replay reader can reconstruct the
resume point from the last complete page record (page_idx → tokens = page_idx×4).
The trailer just makes the resume point explicit and cheap to find. Without it,
the reader scans to the last good record.

## 6. Writer (replaces phase A's periodic full snapshot)

`KvLogWriter` (new, replaces/augments `KvStreamWriter` for the log path):

- **On the serve thread** at a checkpoint (prefill periodic checkpoint, and every
  N decode tokens): build the page deltas since the last flushed page — for each
  QSA layer, the cells from `last_flushed_cells` to `now`, copied out of the host
  pools (the same `conversation_kv_save(..., unchanged_tokens, ...)` primitive
  already cuts the unchanged prefix).
- **Latest-wins slot**: one pending flush per dialog; a new flush replaces the
  pending one (the obsolete delta is dropped — the next flush re-derives from the
  host pools, so nothing is lost). The writer thread appends the pending flush and
  flushes the file.
- **Low priority**: the writer thread runs at `spill_detail::lower_thread_priority`
  (as BackgroundWriter / KvStreamWriter do).
- **Flush cadence**: append records as pages are produced (buffered); flush the
  file (fsync) at the checkpoint boundary, not per 4-token page — so the I/O is
  ~200 MiB per 16384-token period, written in one calm flush, not 4096 tiny ones.
  This is the "равномерно и спокойно" the user asked for: the delta accumulates
  in the buffer and lands in one bounded write per period.

## 7. Replay reader + Loader

`KvLogReader` (new):
- Reads the header (identity check), then the records in order.
- Builds a `SavedConversation`: for each (layer, page), the last good record's
  payload → `ConversationKv` buffers; joins the `kvmeta` side-car for the running
  state + checkpoints.
- **Stop/continue at record boundaries**: the reader stops after a whole page
  flush (all 12 layers + indexer of a page_idx) and can continue from there — the
  same idempotent stop/continue the session-file Loader has (SessionLoadState,
  session_file_load_resume), reused at the record granularity.
- **Consistency**: valid up to the last record with a good CRC; the resume point is
  the last complete page flush (page_idx → tokens = page_idx×4), or the kvmeta's
  checkpoint marker.

The Loader (ConversationLoader) reads the log like a session file: it is told the
conv id, loads from `conv-<serial>.kvlog` + `.kvmeta`, stops at a page boundary
when RAM is short, continues from there. The existing stop/continue machinery
(SessionLoadState, admit_part gate) is reused.

## 8. Consistency and interruption

- A crash mid-append leaves the log valid up to the last record with a good CRC;
  the dialog resumes at the last complete page flush before it.
- The kvmeta side-car is written atomically (guarded rename), so it is either the
  old or the new state, never torn.
- A dialog whose log is corrupt past its last good record re-prefills from the
  kvmeta's checkpoint (the existing rewind semantics) — I8.
- Supersede: a longer log (more pages) replaces the shorter one's resume needs;
  the spill tier's supersede rule (a prefix entry is dropped when a longer one
  exists) applies by serial.

## 9. What changes vs phase A (full snapshot stream)

| | Phase A (today) | Phase A′ (this log) |
|---|---|---|
| Unit | full snapshot per checkpoint | page delta per boundary |
| I/O per 16k period | ~1 GiB (rewrite prefix) | ~200 MiB (new pages only) |
| Total I/O for 85k | ~3 GiB (sum of snapshots) | ~1.4 GiB (KV once) |
| Cadence | racy (persist behind prefill) | calm (one flush per period) |
| Format | session file (rewrite) | append-only log + kvmeta |
| Resume | checkpoint boundary | page boundary (finer) |

## 10. Phases of implementation

- **A′.1 — format + writer + unit tests** (this chunk): the kvlog format (§1-5),
  KvLogWriter (§6), a replay reader (§7) that round-trips a synthetic dialog;
  unit tests — append, CRC-torn-tail valid-to-last-good, latest-wins supersede,
  replay reconstructs the KV, identity binding. No engine wiring yet.
- **A′.2 — Loader integration**: the Loader reads the log (§7), stop/continue at
  page boundaries, joins kvmeta; tests — stop mid-load, continue, corrupt tail.
- **A′.3 — engine wiring**: replace phase A's hook with the log writer at
  checkpoints + decode; flag `--kv-log` (or reuse `--kv-stream-every`); log line;
  monitor indicator; legacy mode unchanged.
- **A′.4 — live test**: a 90k prefill shows calm ~200 MiB/period appends (not
  racy 1 GiB snapshots); a resume reads the log back; interruption valid-to-boundary.

## 11. Open questions (answered before code)

1. **kvmeta side-car vs state in the log**: the running state (~120 MiB) in a
   separate `.kvmeta` session file (rewritten rarely), or appended into the log at
   checkpoint boundaries? Proposal: side-car (simpler log, state is small+fixed).
2. **Flush cadence**: one flush per checkpoint period (~200 MiB), or per page
   boundary (4096 tiny flushes)? Proposal: per period (calm, bounded).
3. **CRC**: crc32c per record (cheap, detects torn tail)? Proposal: yes.
4. **Flag**: reuse `--kv-stream-every` (N = decode page-flush period) or a new
   `--kv-log`? Proposal: reuse `--kv-stream-every` (it already means "stream the
   KV"; the log is the mechanism, the flag the on/off + period).
5. **Phase A fate**: replace the full-snapshot stream writer entirely, or keep it
   as a fallback? Proposal: replace (the log supersedes it); keep the code path
   behind a flag until the log is proven live.

## 12. Risks

- New on-disk format: costly to change later. Mitigated by the CRC + identity +
  atomic header (a torn/corrupt log is detected, never misread).
- The log is finer-grained than the session file (page vs whole): the replay reader
  and Loader must handle stop/continue at page boundaries — more states than the
  layer-boundary load today. Mitigated by reusing the SessionLoadState machinery.
- Two files per dialog (kvlog + kvmeta): the spill tier's adoption/eviction must
  treat the pair as one entry. Mitigated by the shared serial.
