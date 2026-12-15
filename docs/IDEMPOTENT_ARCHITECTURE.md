# Idempotent KV architecture — FINAL plan (v4)

Status: design approved (all open questions answered by the user), ready to
implement. Phase A can start immediately; C/D depend on the Q1(a) integration.

The one-line brief: **the generation memory mechanism stays exactly as it is;
the user's idempotent logic is layered on top of it.**

## 0. Answers locked (the user's decisions)

- **Q1 = (a).** The server passes the queued conv-id list with each request; the
  engine learns queued[0..n] from it. (See §5 for the integration.)
- **Q2 = accept the tail lag.** After the last checkpoint a tail of up to N tokens
  is not on SSD; it is re-prefilled on the next use (existing rewind semantics).
  Phase E (append-only log) is OPTIONAL and only if phase A's measured I/O is too
  heavy — it is NOT needed for zero lag.
- **Q4 = LRU among unprotected; queued[0] protected.** Eviction is LRU
  (oldest-first from the end). queued[0] is protected (never evicted). When a
  queued[1] preload needs room, it proceeds by evicting the LRU-oldest
  unprotected entry — which may be the just-finished dialog's host copy. The live
  copy is just an LRU entry, not specially kept.
- **Q5 = keep.** A cancelled request keeps its partial SSD copy (valid up to the
  last checkpoint); the next identical request resumes it idempotently.
- **Q6 = confirmed.** Prefix restore from A: a new request sharing A's prefix
  loads A's snapshot and re-prefills only the divergent tail.
- **Q3 = resolved by code.** The host copy holds every cell and is the resting
  place; there is no "SSD->VRAM direct" branch. No new generation mode.

## 1. How Strata lays out a dialog's memory (measured foundation — unchanged)

- **KV is per-layer.** A dialog's KV is a `vector<ConversationKv>`
  (`conversation_cache.hpp:83`): one entry per layer (main, then draft), each with
  `k, v, k_scale, v_scale, pooled` + geometry.
- **The host copy holds EVERY cell and is authoritative** during generation
  (`generate.cpp:26056`), in RAM (`host_live`). This is the dialog's resting place.
- **VRAM is only a sliding resident window** (`--kv-resident N`, min 20480;
  `generate.cpp:857, 1302`). `kv_live` is this window, not the dialog. Generation
  writes the VRAM window slot AND the host copy (`kv_append_*`).
- **A snapshot = the host copy.** `SavedConversation` (`conversation_cache.hpp:215`)
  = `live` (running state) + `checkpoints` + `kv` (all layers). The park path
  already builds this from the host copy. "Stream to SSD" = read the host copy and
  persist it — a read-only hook, no generation change.
- **kv_mode 1 is identical in both cache modes** (`generate.cpp:1132`).
- **conv-id is an engine-side hash.** `SessionHasher` (FNV-1a 64 + config
  fingerprint, `conversation_file.hpp:31`); the engine logs `conv=%08llx`. The
  server learns it only by parsing the log — so the server cannot recompute it
  (§5 covers how the engine hands it over).

## 2. Final invariants (fully determined)

- **I1. Stream during generation, zero at end.** During prefill and decode the
  host copy is streamed to SSD continuously. At the end of generation NOTHING is
  written. (Tail lag ≤ N tokens accepted — Q2.)
- **I2. SSD is the source of truth; RAM is a pure cache; VRAM is a window.** SSD
  holds a copy of every dialog. The host copy (RAM) is a cache, authoritative only
  during generation. The VRAM window is derived from the host copy (mode 1
  unchanged).
- **I3. Eviction never writes; LRU; only queued[0] protected.** Eviction never
  writes (the copy is on SSD). LRU, oldest-first from the end. Protected: exactly
  queued[0]. The live copy is an ordinary LRU entry (Q4).
- **I4. A finished dialog's host copy stays in RAM** as an ordinary cache entry,
  evictable like any other. (The "return VRAM->RAM" is free — the copy is already
  there.)
- **I5. Parking does not exist.** No park writes, no "parked" rows, no sink at the
  end of generation. The request returns to the queue, full stop.
- **I6. The loader is a worker; the RAM gate is removed.** It is told which conv
  ids are needed and loads them idempotently (stop at a layer boundary, continue)
  into the host copy; callers wait. No min-free gate: admission is by eviction,
  protection is only queued[0].
- **I7. The writer is never clogged.** One latest-wins slot per dialog; a push
  while the writer is busy replaces the pending snapshot. No backlog by
  construction.
- **I8. Evicted from SSD => full re-prefill.** Nothing is recoverable beyond the
  checkpoint.

## 3. Request lifecycle (final)

1. A request arrives (server-side queue; the engine serves one at a time). The
   server passes the queued conv-id list with it (§5).
2. Conv id = SessionHasher(dialog ids + config fingerprint).
3. The engine protects queued[0] (the request being served) and hands queued[1..n]
   to the loader worker, which preloads them into the host copy (idempotent,
   stop/continue, evicting LRU-oldest unprotected entries).
4. The loader worker guarantees the served request's KV: RAM entry -> done; else
   load SSD -> host copy (every cell), evicting to fit.
5. Generation runs (host copy authoritative, VRAM window over it — mode 1
   unchanged); the stream writer pushes snapshots to SSD at periodic prompt
   checkpoints and every `--kv-stream-every N` decode tokens (latest-wins, low
   priority).
6. End: no writes. The host copy stays as a cache entry. The request returns to
   the server queue.
7. While idle, the loader worker preloads queued[1..n] (queue order), evicting
   LRU-oldest unprotected entries; queued[0] is never evicted.

## 4. Phases

### Phase A — stream writer (start now; no dependency on Q1)
Read-only hook on the host copy at checkpoints.
- `StreamWriter`: latest-wins slot + low-priority worker; `push(image, identity)`;
  `wait_idle()`; stats (pushes, persisted, dropped-obsolete).
- Hooks: periodic prompt checkpoints + every `--kv-stream-every N` decode tokens
  (flag, default 0 = off; the idempotent profile sets it on).
- Persist via `ConversationSpill::put` (session_file_write + guarded rename +
  supersede). Log line per snapshot; monitor "stream" indicator for the live
  dialog.
- **Generation code is not touched** — the snapshot is read from the host copy.
- Tests: latest-wins (push N while busy => only the last persists), supersede,
  atomicity (a failed write leaves the old entry), off-by-default; live — SSD
  writes visible during a 90k prefill, the live dialog's SSD entry grows.
- Measure (Q7): SSD write bandwidth during prefill, serve-thread copy cost per
  checkpoint, latest-wins drop rate, RAM available once the gate is gone.

### Phase B — parking ceases to exist
- End of generation: no spill write; the host copy stays as a cache entry.
- The park/spill sink path and BackgroundWriter queue are removed for the live
  dialog.
- Monitor: states become live / cached / on SSD / loading; "parked" disappears.
- Tests: no disk writes at end of generation; evict-then-restore reads the fresh
  stream entry; legacy mode byte-identical (flag off).

### Phase C — loader worker + gate removal + queue visibility (needs Q1(a))
- Worker thread loads needed conv ids (idempotent stop/continue) into the host
  copy; the serve path waits instead of loading inline.
- The RAM gate (min-free) is removed in idempotent mode: the loader admits by
  evicting unprotected entries.
- Queue visibility (§5): the engine receives queued[0..n]; protect(queued[0]);
  hand queued[1..n] to the worker for preload.
- Tests: concurrent preload; stop/continue under real pressure (external RAM
  occupancy); protection holds (queued[0] never evicted); a cancelled request's
  partial copy resumes (Q5).

### Phase D — priorities and RAM<->VRAM swap
- LRU among unprotected; queued[0] protected (Q4). A queued[1] preload evicts the
  LRU-oldest unprotected entry (may be the live copy).
- Swap test: with two queued dialogs, loading queued[1] proceeds while queued[0]
  stays protected; the live copy is evictable.
- Tests: eviction order is LRU; queued[0] survives; preload of queued[1] evicts
  the oldest; prefix restore from A re-prefills only the divergent tail (Q6).

### Phase E — append-only KV log (OPTIONAL; only if phase A's I/O is too heavy)
- Cheap tail appends (~224 KB per page boundary) instead of full snapshots.
- Replay reader; loader reads the log like a session file (stop/continue at record
  boundaries); valid up to the last complete record.
- NOT required for the tail lag (Q2 accepts it) — only if the periodic full
  snapshots prove too heavy.

## 5. Q1(a) integration — how the engine learns the queue

The engine serves one request at a time and never sees the queue (`ready_q` is in
server.py; the engine boundary is `Engine.generate(prompt_ids, max_new, sampling,
cancel)`). The conv-id is an engine-side `SessionHasher` value the server cannot
recompute. So:

1. **The engine exposes `conv_id_for(prompt_ids)`** (a lightweight, deterministic
   query — the same SessionHasher the engine uses at admission). The server calls
   it for each queued request to get its conv-id.
2. **The engine boundary carries `queued_convs`** (a new param/control message):
   the list of conv-ids to preload, queued[1..n] (queued[0] is the request being
   served, identified by the request itself).
3. **The engine:** protect(queued[0]); hand queued[1..n] to the loader worker for
   preload. The worker loads them in queue order, evicting LRU-oldest
   unprotected entries.

Implementation notes: the exact boundary extension (a param on `Engine.generate`
vs a separate control call) is a phase-C detail; the conv-id query must be
consistent with the admission hash (same seed + config fingerprint). If the
server-side queue is empty (single request), `queued_convs` is empty and the
engine behaves as single-request (protect only the live dialog) — a safe default.

## 6. What does NOT change

- Mode-1 streaming inside a dialog (host copy authoritative, VRAM window over it).
- Session-file format, identity fingerprints, persist/adopt (phases A-D).
- The idempotent loader's read path (it reads session files; the stream writes
  session files).
- Legacy mode (flag off => current behaviour).

## 7. Risks

- Phase A I/O volume during prefill: one write per checkpoint period, bounded by
  latest-wins; measured in Q7. If too heavy, phase E (append-only log) is the
  escape hatch.
- Phase B is a behaviour change: with the accepted tail lag (Q2), the next use
  re-prefills the tail — acceptable by design.
- Phase C/D depend on the Q1(a) integration; until it lands, the engine ships
  single-request (protect only the live dialog), which is a safe subset.
