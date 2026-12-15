# Idempotent conversation-cache mode — structure (branch `idempotent-kv`)

## What changes (variant X)
- **Untouched:** KV streaming inside a dialog (mode 1: VRAM window + host copy). Stays as original.
- **New mode:** the conversation-cache (park/restore BETWEEN dialogs) becomes idempotent.
  Selected by `--conversation-cache-mode idempotent|legacy` (default `legacy` for now).

## Core idea
SSD is the source of truth for every dialog's KV. "Loading" a dialog is an **idempotent,
resumable** SSD→RAM read: it can be interrupted (cancel, restart, two identical requests)
and simply continues from the byte it reached. There are no transient states — no
BackgroundWriter queue, no RAM gate, no prefix-restore state machine. Eviction is plain
LRU-from-tail with `queued[0]` pinned.

## Modules
1. **`CacheStore`** — SSD-backed store keyed by conversation id. Reuses the existing
   session-file format + spill tier (identity, persist/adopt, hashing). Not rewritten.
2. **`Loader`** — idempotent SSD→RAM loader. Per-conversation progress (bytes done) so an
   interrupted load resumes. One loader per needed dialog; the serve loop asks for the
   dialogs it needs (queued[0], queued[1]) and waits.
3. **`Evictor`** — LRU from the tail (oldest dialogs first); `queued[0]` never evicted.
   No RAM gate: if RAM is short, the loader keeps what fits and the rest streams SSD→VRAM.
4. **Serve-loop integration** — on request: ensure the dialog is loaded (Loader); on
   switch: Evictor drops the oldest. The legacy park/restore/BackgroundWriter path is
   bypassed entirely in this mode.

## Why this removes the old pain
- **Writer backlog:** gone — there is no async writer; loads are synchronous-but-resumable.
- **RAM-gate refusals:** gone — no gate; short RAM just means less is cached in RAM.
- **Prefix-restore states:** gone — a load is either complete or resumes; no partial states.
- **Crash consistency:** the SSD copy is valid to the last checkpoint (`session_deepest_checkpoint`);
  a torn load resumes, a torn write is re-done idempotently.

## Integration points (to confirm while implementing)
- The conversation cache lives in `generate.cpp` (serve loop). The new mode branches at the
  park/restore decision points.
- Reuse: `ConversationSpill` (SSD tier), `session_file_read/write`, identity/persist/adopt.
- Remove later: BackgroundWriter, RAM-gate, prefix-restore, soft-RAM hack — once proven.

## Implementation order
1. `Loader` (idempotent SSD→RAM, resumable) + progress tracking. Unit-test: interrupt/resume.
2. `Evictor` (LRU + queued[0] pin). Unit-test: eviction order.
3. Wire into serve loop behind `--conversation-cache-mode`.
4. Live A-B-C switch test; compare to legacy.
5. Delete the legacy crutch path (BackgroundWriter/RAM-gate/prefix-restore/soft-RAM).
## Status

- **Phase 1 (Loader) - done** (this branch): `session_file_load_resume` in
  `conversation_file.{hpp,cpp}`.  A load stops at any K/V layer boundary and
  continues from there; `SessionLoadState` is the whole progress.  The payload
  hash is snapshotted at every boundary (`SessionHasher::snapshot/restore`), so a
  load split over many calls verifies like one whole read.  The per-part gate
  (`SessionReadLimits::admit_part`) stops the load at a boundary when the budget
  runs out (memory-class stop); corruption and identity mismatches fail closed.
  Test: `conversation_file_resume_test` (stops at every boundary, cancel/resume,
  torn files, progress); the whole-read tests pass unchanged.
- Phase 2 (Evictor): LRU from the tail, queued[0] pinned - on the ConversationCache.
- Phase 3: serve-loop wiring behind `--conversation-cache-mode idempotent|legacy`.