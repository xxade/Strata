# Incremental parking (P6) — design

## Problem
Every park writes the whole KV snapshot (~3.5 GiB at 256k). Re-parking a conversation that
only grew rewrites the unchanged prefix. Under a burst of switches the background writer's
backlog (16–21 s per image) exhausts RAM and causes restore refusals.

## Goal
A re-park appends only the new tail (delta) instead of rewriting the whole image. The first
park is unchanged (a full write). Steady-state multi-agent switching then costs ~the delta,
not ~the whole context, per switch.

## Verified facts (from the code, not assumed)
- The main model's KV (`kv_mode` 0/1) is laid out **linear in token position**: `layout()`
  (conversation_snapshot.cpp:41) gives `cells = roundup(upto, page_size)` and
  `data = cells * n_head_kv * per`. The prefix is byte-stable as the conversation grows —
  causal attention never rewrites past K/V.
- The ring (`kv_mode==2`, `block % n_slots`) is **only the MTP drafter's sliding window**,
  per conversation — not the main model, and not shared between conversations.
- Physical VRAM chunks (elastic VMM, layer.cpp:635) are reused across pools, but a parked
  snapshot is an **independent on-disk copy**, so chunk reuse cannot invalidate it. New chunks
  are zeroed on hand-off ("another pool's cells, an expert").
- The KV is already streamed through a `read` callback (`SessionKvSource.read`), so the write
  path never needs a full host capture — the machinery for incremental streaming exists.

## Format: split the monolithic session file
The current file is `header + payload(state+checkpoints+KV) + trailer(hash)` — monolithic, so a
tail cannot be appended. Split it into two files per conversation:

1. **Meta** (rewritten each park; small): geometry, identity, checkpoints, live running state,
   and the KV-log descriptor — `{log_path, tokens_written, per-layer layout, format flags}`.
2. **KV log** (append-only; the bulk): raw per-layer KV cells in token order. The first park
   writes tokens `0..N`; a re-park appends `N+1..M`. No per-cell headers inside the log — the
   layout lives in the meta.

A version flag distinguishes the split format from the legacy monolithic one.

## Write path
- Each conversation tracks `kv_tokens_written` (in its meta).
- On re-park: if geometry + identity + format match the log and the new image's prefix is the
  log's prefix, append only cells `written..current` to the log, then rewrite the (small) meta.
- Any mismatch (different geometry, a rewritten prefix, a non-appendable ring) falls back to a
  full write — correctness never depends on the fast path.

## Read path
Read meta + KV log, reconstruct the `SavedConversation` exactly as today's `session_file_read`
does from a monolithic file. The prefix-restore (P4) reads a byte range of the log the same way
it reads a range of today's payload.

## SSD tier
An entry becomes `{meta, kv_log}`. LRU eviction, the 32 GiB cap, and persist/adopt-on-restart
handle both files as a unit (the serial names both).

## Backward compatibility
Legacy monolithic session files stay readable (version flag in the header). Only new writes use
the split format. A rollback to the previous engine reads old entries and ignores/rewrites new
ones as full snapshots.

## Phasing
1. Format + meta/KV-log split, full-write-only (no delta yet) — proves the split round-trips.
2. Append-delta on re-park + prefix-restore over the log.
3. SSD-tier integration (base+delta as a unit, persist/adopt).
4. Tests: append-stability, restored-state-equals-original, write-volume-is-the-delta.

## Risk controls
- Correctness path (full write) is always available; the delta is an optimisation gated on a
  prefix-match check.
- The legacy format is never removed, so a rollback is `components use <old>`.