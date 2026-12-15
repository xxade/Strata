# KV stream to SSD — work plan (branch idempotent-kv, after the idempotent cache mode)

Status: PLAN, awaiting approval. No code yet.

## 0. Goal and observable outcome

During prefill and generation the engine writes the dialog's KV to the SSD tier
continuously: the SSD copy of the live dialog is always fresh, so

- disk writes are visible while a long prompt is being read (the complaint that
  started this: no writes during a 42-58 s prefill);
- evicting the dialog from RAM is free (its copy is on the SSD);
- parking on a switch becomes a no-op or a meta update (phase 2);
- an interrupted generation leaves a valid SSD copy up to the last checkpoint
  (atomic guarded rename), and the resume point is that checkpoint's boundary.

The within-dialog KV streaming (mode 1: VRAM window + host copy authoritative)
is NOT changed by this work. The host pool stays the source during generation;
the stream duplicates it to SSD asynchronously.

## 1. What exists today (measured, not assumed)

- `kv_append_*` writes the host copy (pinned RAM) + the VRAM window slot;
  call sites layer.cpp:1282-1293, mtp.cpp, verify.cpp.
- Session files: `session_file_write` (atomic guarded rename), identity
  (model/config fingerprints), persist/adopt, hashes; `ConversationSpill` tier
  with entries, budget, LRU, supersede (`drop_superseded`), `touch`.
- `BackgroundWriter`: async queue used for park writes (the thing phase 5 will
  remove; the stream writer absorbs its role for the live dialog).
- Checkpoints: periodic ones during prompt reading every `--prompt-cache-every`
  (default 16384 tokens, generate.cpp:16188), tail checkpoints, a checkpoint
  pool (`ckpt_pool`).
- The park path builds a `SavedConversation` (running state + KV copies) and
  hands it to the sink; `spill_ready`/`spill_write`/`spill_put` exist.
- Idempotent loader: `session_file_load_resume` + `ConversationLoader`
  (stop at a layer boundary, continue) — reads session files.
- Snapshot size (measured in the 90/100/120k stress): ~120 MiB fixed +
  ~15.6 KB/token; a 100k-token dialog ≈ 1.6 GiB.
- The SSD tier today gets entries only at park/evict time — hence no writes
  during prefill. That is the gap this plan closes.

## 2. Design decisions (and the alternatives rejected)

### D1. Periodic snapshots first, append-only page log later (phase 3)
Rejected "append-only log now": it needs a new on-disk format (page records +
CRC + meta), a replay reader, new resume logic, and a rewritten
`conversation_kv_source` — a phase of its own, and the P7 plan itself lists it
as the risky part. Periodic snapshots reuse the atomic write, the identity,
the persist/adopt, the supersede and the idempotent Loader for free, and they
already give the observable outcome (writes during generation, fresh SSD copy).
Phase 3 (log) happens only if phase 1's I/O profile shows the periodic writes
are too heavy.

### D2. Latest-wins slot, not a queue
One pending image per dialog. A push while the writer is busy REPLACES the
pending image (the older snapshot is obsolete — a stale copy is worse than a
late one). The writer thread persists at low priority (the BackgroundWriter's
thread-priority trick). No unbounded queue, no backlog by construction.

### D3. Snapshot build on the serve thread, persist off it
The host-pool copy must not race with generation writing it, so the copy
happens on the serve thread at a checkpoint; the writer thread only reads the
finished image and writes the file. Cost per push: one memcpy of the current
image (≈120 MiB…1.6 GiB) — at the decode rate (100 tok/s, checkpoint every
16384 tokens ≈ every 164 s) negligible; during prefill (1800 tok/s ≈ every 9 s)
a ~0.2 s copy per push — acceptable, and phase 2 can stretch the period.

### D4. Hook: existing checkpoints, plus a decode period
Prefill: piggyback on the periodic prompt checkpoints (`--prompt-cache-every`).
Decode: every `--kv-stream-every N` generated tokens (default 4096; the decode
loop already computes done-token counts). One flag controls the stream:
`--kv-stream-every N` (0 = off). Default in idempotent mode: on; legacy: off
(no behaviour change until asked).

### D5. Consistency on interruption
The guarded rename makes each persisted snapshot atomic: an interrupted
generation leaves the last complete snapshot valid; its deepest checkpoint is
the resume point (existing semantics, existing loader). No WAL needed for
phase 1 (the session file is the WAL).

### D6. Entry lifecycle in the SSD tier
One entry per live dialog, superseding its own previous entry
(`drop_superseded` already deletes entries a newer snapshot covers). The RAM
tier keeps its entries; the link RAM↔SSD is the dialog's conv id (existing
conv= tags). Phase 2 uses the link to skip the write on evict/park.

## 3. Phases, deliverables, tests

### Phase 1 — stream writer (this phase)
- `StreamWriter` (new, header-only or core): latest-wins slot + low-priority
  worker thread; `push(image, identity)`; `wait_idle()`; stats (pushes,
  persisted, dropped-obsolete).
- Hook in the serve loop: at a periodic prompt checkpoint and every
  `--kv-stream-every` decode tokens, build the current image (the park path's
  build code, factored out so both use it) and push it.
- Persist via `ConversationSpill::put` (session_file_write + guarded rename +
  supersede). The entry carries the dialog's identity as today.
- Flag `--kv-stream-every N` (default 0 = off; the idempotent profile sets 4096).
- Log line per persisted snapshot (tokens, MiB, ms) — the monitor and the log
  show the stream; the Memory State card gains a "stream" indicator (last
  snapshot time/size of the live dialog).
- Tests: unit — latest-wins (push N while busy ⇒ only the last persists),
  supersede (a second push replaces the first entry), atomicity (a failed
  write leaves the old entry), off-by-default; live — a 90k prefill shows SSD
  writes while reading (log lines), and the live dialog's SSD entry grows.
- Regression: the whole existing suite (file/prefix/spill/reclaim/resume/
  loader/cache) stays green; legacy mode byte-identical behaviour.

### Phase 2 — eviction and parking become free
- Evict a RAM entry whose SSD copy is fresh (covers all parked tokens): drop
  the RAM entry, keep the SSD entry (no sink write).
- Park on a switch: if the dialog's SSD entry is fresh up to the last
  checkpoint and the advance past it is ≤ `--conversation-cache-rewind-keep`
  (existing knob), skip the write and accept the lag (the tail is re-prefilled
  later — existing semantics); otherwise write as today.
- Tests: evict-with-fresh-copy writes nothing to disk; park-with-lag skips;
  park-with-big-advance writes; restore after either reads the fresh entry.

### Phase 3 — append-only page log (optional, decision after phase 1's I/O profile)
- Format: header (identity, version) + page records {layer, page_idx, cells,
  len, crc} + page data; append-only; replay = last record per (layer,page).
- Writer: append at page boundaries (4 tokens × 53 layers ≈ 224 KB per append).
- Reader: replay into a `SavedConversation`; the Loader reads it like a session
  file (stop/continue at record boundaries).
- Consistency: valid up to the last complete record; resume at the checkpoint
  boundary covering it.
- Only if phase 1 shows the periodic writes are too heavy (they are ~120 MiB+
  each; the log is ~224 KB per append).

### Phase 4 — remove what the stream replaces
- The park write path and the BackgroundWriter queue for the live dialog
  (the legacy crutches): park/evict go through the stream entry; the writer
  queue disappears. This is the phase-5 deletion, now justified.

## 4. What this phase does NOT change
- mode-1 streaming inside a dialog (VRAM window + host copy authoritative);
- the idempotent loader's read path (it reads session files; the stream writes
  session files);
- the monitor's Memory State bars (the stream indicator is additive);
- legacy mode behaviour (flag off).

## 5. Open questions (answered before code)
1. Decode period: 4096 tokens default OK, or another number?
2. Prefill: piggyback on `--prompt-cache-every` (16384) or a separate, finer
   period for the stream during prefill?
3. Phase 2 lag tolerance: reuse `--conversation-cache-rewind-keep` or a new knob?
4. Should the stream also run in legacy mode when the flag is given (testing),
   or is the flag idempotent-only?

## 6. Risks
- I/O volume during prefill: one ~120 MiB…1.6 GiB write per checkpoint period;
  latest-wins bounds the backlog, but the write bandwidth is real (measured in
  phase 1, that is exactly what the live test reports).
- Copy cost on the serve thread at a checkpoint (D3): bounded, measured.
- SSD tier budget: live dialogs now occupy entries continuously; the 32 GiB
  cap and supersede bound it (one entry per dialog).