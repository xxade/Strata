# Idempotent KV architecture — target design (v2)

Status: PLAN, awaiting approval. No code yet.
Supersedes parts of docs/KV_STREAM_PLAN.md: phases 2 and 4 are redefined by the
user's rules 1-10 (park ceases to exist; the RAM gate is removed; the loader
becomes a worker). KV_STREAM_PLAN phase 1 (stream writer) survives unchanged as
phase A below.

Sources: the user's ten rules (re-pasted) + the measured state of branch
idempotent-kv (idempotent cache phases 1-3b done, loader, spill, protect).

## 0. The ideology, in one paragraph

SSD is the only source of truth. Every dialog ever seen has a fresh copy on
SSD because generation streams its KV there continuously. RAM is a pure cache:
everything in it is evictable without a write, oldest-first from the end, except
queued[0]. A request arrives, the loader worker brings its KV from SSD (as much
as fits, continuing idempotently), generation runs and streams to SSD, the
request ends WITHOUT any write and simply goes back to the queue. Parking does
not exist.

## 1. Invariants

- I1. During generation (prefill and decode) the KV is streamed to SSD
  continuously. At the end of generation NOTHING is written.
- I2. SSD holds a copy of every dialog; SSD is the source of truth. RAM = pure
  cache. VRAM = a sliding window over the host copy (mode 1 unchanged during
  generation).
- I3. Eviction never writes (the copy is on SSD). Oldest-first from the end.
  Protected: exactly queued[0] (one entry).
- I4. A finished dialog's host copy stays in RAM as a cache entry (the "return
  VRAM->RAM" of rule 1 is free — the host copy already exists; it is just not
  freed). It is evictable like any other entry.
- I5. No park state anywhere: no park writes, no "parked" rows, no sink at the
  end of generation. The request goes back to the queue, full stop.
- I6. The loader is a worker: it is told which conv ids are needed and loads
  them idempotently (stop at a layer boundary, continue from there); callers
  wait for the load. The RAM gate (min-free) is REMOVED by design: admission is
  by eviction, protection is only queued[0].
- I7. The stream writer can never be clogged: one latest-wins slot per dialog;
  a push while the writer is busy replaces the pending snapshot.
- I8. A cache evicted from SSD (gone/expired) means a full re-prefill — nothing
  is recoverable beyond what the checkpoint says.

## 2. What exists vs what changes (measured)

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

## 3. Request lifecycle (target)

1. A request arrives (server-side queue; the engine serves one at a time).
2. Conv id computed from the prompt hash.
3. The loader worker guarantees its KV: RAM entry -> done; else load from SSD
   (idempotent, resumable), admitting by evicting others (protecting only
   queued[0]).
4. Generation: KV goes to the VRAM window + host copy (mode 1 unchanged); the
   stream writer pushes snapshots to SSD at periodic prompt checkpoints and
   every `--kv-stream-every` decode tokens (latest-wins, low priority).
5. End: no writes. The host copy remains as a cache entry. The request returns
   to the server queue.
6. While idle, the worker preloads queued[1..n] from SSD into RAM by queue
   priority (requires Q1 answered).

## 4. Phases

### Phase A — stream writer (= KV_STREAM_PLAN phase 1, unchanged)
StreamWriter: latest-wins slot + low-priority worker; `push(image, identity)`;
`wait_idle()`; stats. Hooks: periodic prompt checkpoints + every
`--kv-stream-every N` decode tokens (flag, default 0 = off). Persist via
`ConversationSpill::put` (session_file_write + guarded rename + supersede).
Log line per snapshot; monitor "stream" indicator for the live dialog.
Tests: latest-wins, supersede, atomicity, off-by-default; live — SSD writes
visible during a 90k prefill, the live dialog's SSD entry grows.

### Phase B — park ceases to exist
- End of generation: no spill write for the live dialog; its host copy stays as
  a cache entry.
- The park/spill sink path and BackgroundWriter queue are removed for the live
  dialog (this was phase 4 of KV_STREAM_PLAN, now pulled forward and widened).
- Monitor: states become live / cached / on SSD / loading; "parked" disappears.
Tests: no disk writes at end of generation; evict-then-restore reads the fresh
stream entry; legacy mode byte-identical (flag off).

### Phase C — loader worker + gate removal
- Worker thread loads needed conv ids (idempotent stop/continue); the serve path
  waits for its conv's load instead of loading inline.
- The RAM gate (min-free) is removed in idempotent mode: the loader admits by
  evicting unprotected entries.
- protect() fed with queued[0] — BLOCKED on Q1 (queue visibility). Without Q1:
  phase C ships single-request (protect the live dialog while it serves).
Tests: concurrent preload; stop/continue under real pressure (external RAM
occupancy); protection holds.

### Phase D — priorities and RAM<->VRAM swap
- Queue entries outrank the live dialog's copy for RAM (rule 7).
- Swap test: with two queued dialogs, loading queued[1] outranks keeping the
  live copy — unless it is the same dialog.
Order among unprotected entries needs Q4 answered first.

### Phase E — append-only KV log (optional)
- Cheap tail appends (~224 KB per page boundary) instead of full snapshots:
  removes the end-of-generation tail lag (Q2) without a big write.
- Replay reader; loader reads the log like a session file (stop/continue at
  record boundaries); valid up to the last complete record.
- Trigger: Q2 demands zero tail lag, or phase A's measured I/O is too heavy.

## 5. What does NOT change

- Mode-1 streaming inside a dialog (VRAM window + host copy authoritative
  during generation).
- Session-file format, identity fingerprints, persist/adopt (phases A-D).
- The idempotent loader's read path (it reads session files; the stream writes
  session files).
- Legacy mode (flag off => current behaviour).

## 6. Open questions / data needed

Q1 (blocking C/D). QUEUE VISIBILITY. The engine serves one request at a time
and never sees the queue (verified: no queue in generate.cpp; ready_q lives in
server.py). Rules 1/7/8 need the engine to know queued[0..n]. Options:
  (a) the server passes the queued conv-id list with each request (a hint);
  (b) the engine grows its own queue (large change);
  (c) ship C/D single-request: protect only the live dialog, no preload.
Which one?

Q2. ZERO WRITE AT END (rule 2). After the last checkpoint, a tail of up to N
tokens is not on disk. Options: accept the tail lag (it is re-prefilled on the
next use — existing rewind semantics), allow one final push (a full snapshot,
~1.6 GiB — exactly the write rule 2 forbids), or phase E's cheap append.
Recommendation: accept the lag in A/B; phase E if zero lag is demanded.

Q3. SSD->VRAM DIRECT (rule 1). The VRAM window is ~203 MiB; a 100k dialog's KV
is ~1.6 GiB — the window cannot hold it. Once the gate is removed and everything
is evictable, the loader always fits everything in RAM by evicting, so
SSD->VRAM can only ever be a staging window during generation, never a resting
place. Confirm that reading. Or is a mode wanted where generation runs with KV
partly on SSD (page-by-page reads)? (That is a new mode, larger than phase C.)

Q4. EVICTION ORDER among unprotected entries. Rule "always remove oldest from
the end" (LRU) vs rule 7 "queued outranks the live copy": when preloading
queued[1] needs room and the only evictable thing is the just-finished dialog's
copy (the newest entry), is it evicted or kept? Proposal: protection =
queued[0]; among the rest, eviction = LRU, but a queued pre-load may evict the
live copy first. Confirm or give the exact order.

Q5. CANCELLED REQUESTS (rule 3). Keep the partial SSD copy (valid up to the last
checkpoint; the next identical request resumes idempotently) or drop it?
Proposal: keep.

Q6. PREFIX RESTORE FROM A (rule 5). Confirm: a new request sharing dialog A's
prefix loads A's snapshot and re-prefills only the divergent tail. The restore
path lost its prefix crutch in phase 3b — verify this still holds over stream
entries (it should: entries are plain session files).

Q7. Measured in phase A (no user input needed): SSD write bandwidth during
prefill, serve-thread copy cost per checkpoint, latest-wins drop rate, RAM
available once the gate is gone.

## 7. Risks

- Without Q1, rules 1/7/8 cannot be implemented fully; C/D ship with
  single-request semantics until the queue is visible.
- I/O volume during prefill (phase A): one write per checkpoint period, bounded
  by latest-wins; measured in Q7.
- Phase B is a behaviour change: if the stream entry is stale at the end
  (tail lag, Q2), the next use re-prefills the tail — acceptable only if Q2 is
  answered "accept".
