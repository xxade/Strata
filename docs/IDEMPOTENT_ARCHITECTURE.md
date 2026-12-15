# Idempotent KV architecture — target design (v3)

Status: PLAN, awaiting approval. No code yet.

The one-line brief: **the generation memory mechanism stays exactly as it is;
the user's idempotent logic is layered on top of it.** This doc explains how the
mechanism actually works (so the plan is grounded, not guessed), maps each of the
user's ten rules onto it, and lists what is still open.

## 0. How Strata lays out a dialog's memory (measured, not assumed)

This is the foundation the plan builds on. Nothing in this section changes.

- **KV is per-layer.** A dialog's KV is a `vector<ConversationKv>`
  (`conversation_cache.hpp:83`): one entry per layer (main layers, then the draft
  layer), each holding `k, v, k_scale, v_scale, pooled` buffers plus geometry
  (cells, heads, head_dim, page_size, pooled_rows, idx_dim).
- **The host copy holds EVERY cell and is authoritative.** During KV streaming
  (`--kv-resident`, kv_mode 1) the host copy is "the identity layout and holds
  every cell" (`generate.cpp:26056`). It lives in RAM (`host_live`, ~2.87 GiB
  pool). This is the dialog's resting place.
- **VRAM is only a sliding resident window.** `--kv-resident N` keeps N cells of
  each QSA layer in VRAM (min 20480; `generate.cpp:857, 1302`). `kv_live` (~203
  MiB) is this window, not the dialog. Generation writes into the VRAM window
  slot AND the host copy (`kv_append_*`: layer.cpp:1282-1293, mtp.cpp,
  verify.cpp).
- **A snapshot = the host copy.** `SavedConversation` (`conversation_cache.hpp:215`)
  = `live` (running state) + `checkpoints` (history) + `kv` (all layers). The park
  path already builds exactly this from the host copy. So "stream to SSD" = read
  the host copy and persist it — a read-only hook, no generation change.
- **kv_mode 1 is identical in both cache modes** (`generate.cpp:1132`): the
  within-dialog streaming does not care whether the between-dialog cache is
  legacy or idempotent.
- **Consequence for rule 1's "SSD->VRAM direct":** it is not needed and does not
  exist as a resting place. The host copy (RAM) holds every cell; the VRAM window
  is derived from it. The loader's only job is SSD -> host copy. Because every
  RAM entry is evictable (except queued[0]), the loader always fits the whole
  dialog by evicting others — there is no "what doesn't fit goes to VRAM" branch.

## 1. The ideology, in one paragraph

SSD is the only source of truth. Every dialog has a fresh SSD copy because
generation streams its host copy there continuously. RAM is a pure cache:
everything in it is evictable without a write, oldest-first from the end, except
queued[0]. A request arrives, the loader worker brings its KV from SSD into the
host copy (evicting to fit), generation runs (host copy authoritative, VRAM
window over it) and streams to SSD, the request ends WITHOUT any write and simply
goes back to the queue. Parking does not exist.

## 2. Invariants

- I1. During generation (prefill and decode) the host copy is streamed to SSD
  continuously. At the end of generation NOTHING is written.
- I2. SSD holds a copy of every dialog; SSD is the source of truth. The host copy
  (RAM) is a pure cache. The VRAM window is derived from the host copy (mode 1
  unchanged during generation).
- I3. Eviction never writes (the copy is on SSD). Oldest-first from the end.
  Protected: exactly queued[0] (one entry).
- I4. A finished dialog's host copy stays in RAM as a cache entry (it was never
  freed). It is evictable like any other entry.
- I5. No park state anywhere: no park writes, no "parked" rows, no sink at the
  end of generation. The request goes back to the queue, full stop.
- I6. The loader is a worker: it is told which conv ids are needed and loads them
  idempotently (stop at a layer boundary, continue from there) into the host copy;
  callers wait. The RAM gate (min-free) is REMOVED: admission is by eviction,
  protection is only queued[0].
- I7. The stream writer can never be clogged: one latest-wins slot per dialog; a
  push while the writer is busy replaces the pending snapshot.
- I8. A cache evicted from SSD (gone/expired) means a full re-prefill.

## 3. Mapping the user's ten rules onto the mechanism (generation untouched)

| Rule | What it says | Where it plugs in (generation untouched) |
|---|---|---|
| 1 | load SSD->RAM; rest SSD->VRAM | Loader worker: SSD -> host copy (every cell), evict to fit. The "rest to VRAM" branch does not exist — host copy is the resting place (§0). |
| 2 | nothing written at end | Stream writer already persisted up to the last checkpoint; end of generation writes nothing. |
| 3 | worker tells which caches it needs, waits | Loader worker with a conv-id set; callers wait for their conv's load. Idempotent stop/continue already exists. |
| 4 | first request works, second queues | Unchanged: server-side queue, engine serves one at a time. |
| 5 | restore prefix with A | A new request sharing A's prefix loads A's snapshot, re-prefills only the divergent tail (existing `conversation_prefix` semantics). |
| 6 | evicted from SSD => re-prefill | I8: no partial recovery beyond the checkpoint. |
| 7 | queue outranks the live copy for RAM | Eviction/priority: protect queued[0]; a queued pre-load may evict the live copy first. Needs Q4 for the exact order. |
| 8 | writer never clogged; RAM gate removed | I7 (latest-wins) + I6 (gate removed, admit by eviction). |
| 9,10 | generation always streams to SSD; parking does not exist | I1 (stream writer) + I5 (park path deleted). |

## 4. What exists vs what changes (measured)

| Piece | Today (idempotent branch) | Target |
|---|---|---|
| SSD copy timing | only at park/evict (spill sink) | continuous stream during generation (phase A) |
| End of generation | park/spill write (sink, BackgroundWriter) | nothing written (phase B) |
| RAM entries | authoritative when parked | pure cache, always evictable except queued[0] |
| RAM gate | min-free-mib 1024 gates admission | removed (phase C); admit by eviction |
| Loader | synchronous on the serve thread (generate.cpp:21705) | background worker, callers wait (phase C) |
| protect() | API exists (conversation_cache.hpp:501), nobody feeds it | fed with queued[0] (phase C, needs Q1) |
| Request queue | invisible to the engine (server.py holds ready_q; single request) | engine must know queued[0..n] (Q1) |
| "parked" in monitor | a state | ceases to exist (phase B) |

## 5. Phases

### Phase A — stream writer (= KV_STREAM_PLAN phase 1)
Read-only hook on the host copy at checkpoints. StreamWriter: latest-wins slot +
low-priority worker; `push(image, identity)`; `wait_idle()`; stats. Hooks:
periodic prompt checkpoints + every `--kv-stream-every N` decode tokens (flag,
default 0 = off). Persist via `ConversationSpill::put` (session_file_write +
guarded rename + supersede). Log line per snapshot; monitor "stream" indicator.
Tests: latest-wins, supersede, atomicity, off-by-default; live — SSD writes
visible during a 90k prefill, the live dialog's SSD entry grows.
**Generation code is not touched** — the snapshot is read from the host copy.

### Phase B — park ceases to exist
- End of generation: no spill write; the host copy stays as a cache entry.
- The park/spill sink path and BackgroundWriter queue are removed for the live
  dialog.
- Monitor: states become live / cached / on SSD / loading; "parked" disappears.
Tests: no disk writes at end of generation; evict-then-restore reads the fresh
stream entry; legacy mode byte-identical (flag off).

### Phase C — loader worker + gate removal
- Worker thread loads needed conv ids (idempotent stop/continue) into the host
  copy; the serve path waits instead of loading inline.
- The RAM gate is removed in idempotent mode: the loader admits by evicting
  unprotected entries.
- protect() fed with queued[0] — BLOCKED on Q1. Without Q1: ship single-request
  (protect the live dialog while it serves).
Tests: concurrent preload; stop/continue under real pressure; protection holds.

### Phase D — priorities and RAM<->VRAM swap
- Queue entries outrank the live dialog's copy for RAM (rule 7).
- Swap test with two queued dialogs; exact order needs Q4.

### Phase E — append-only KV log (optional)
- Cheap tail appends (~224 KB per page boundary) instead of full snapshots:
  removes the end-of-generation tail lag (Q2) without a big write.
- Trigger: Q2 demands zero tail lag, or phase A's measured I/O is too heavy.

## 6. Resolved by the code (was open in v2)

- **Q3 (SSD->VRAM direct): resolved — not needed.** The host copy holds every
  cell (§0); it is the resting place. The VRAM window is derived from it. The
  loader loads SSD -> host copy and evicts to fit; there is no "rest to VRAM"
  branch. No new generation mode is required.

## 7. Still open (need the user)

- **Q1 (blocking C/D). QUEUE VISIBILITY.** The engine serves one request at a
  time and never sees the queue (no queue in generate.cpp; ready_q in server.py).
  Rules 1/7/8 need queued[0..n]. Options: (a) server passes the queued conv-id
  list with each request; (b) engine grows its own queue (large change);
  (c) ship C/D single-request. Which?
- **Q2. ZERO WRITE AT END.** After the last checkpoint a tail of up to N tokens is
  not on disk. Accept the tail lag (re-prefilled on next use), or phase E's cheap
  append? Recommendation: accept in A/B; E if zero lag is demanded.
- **Q4. EVICTION ORDER among unprotected entries.** LRU vs "queue outranks live
  copy" (rule 7): when a queued pre-load needs room and the only evictable thing
  is the just-finished copy (newest), is it evicted or kept? Proposal: protect
  queued[0]; among the rest LRU, but a queued pre-load may evict the live copy
  first. Confirm or give the exact order.
- **Q5. CANCELLED REQUESTS.** Keep the partial SSD copy (valid to the last
  checkpoint; next identical request resumes) or drop? Proposal: keep.
- **Q6. PREFIX RESTORE FROM A.** Confirm the semantics in §3 rule 5 (loads A's
  snapshot, re-prefills the divergent tail). The restore path lost its prefix
  crutch in phase 3b — verify it holds over stream entries.
- **Q7. Measured in phase A (no user input):** SSD write bandwidth during
  prefill, serve-thread copy cost per checkpoint, latest-wins drop rate, RAM
  available once the gate is gone.

## 8. Risks

- Without Q1, rules 1/7/8 cannot be implemented fully; C/D ship with
  single-request semantics until the queue is visible.
- I/O volume during prefill (phase A): one write per checkpoint period, bounded
  by latest-wins; measured in Q7.
- Phase B is a behaviour change: if the stream entry is stale at the end (tail
  lag, Q2), the next use re-prefills the tail — acceptable only if Q2 says accept.
