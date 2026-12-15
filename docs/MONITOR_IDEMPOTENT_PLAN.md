# Monitor under the idempotent cache mode — plan (branch idempotent-kv)

## How the monitor works today
- Data: `terminal/serve/server.py`, `ConvCacheLog` — regexes over the engine's log
  lines ("conversation cache: ..."), state served to the UI.
- UI: `terminal/serve/web/app.js` — the state label ("Restoring/Unloading conversation
  XXXX", lit by the LOADING/UNLOADING lines, cleared by a completion line or 20 s),
  the tiers row (VRAM/RAM/SSD), the per-conversation rows (tokens, size, a three-colour
  bar, a chip "restoring…/unloading…/loaded/unloaded"), the indeterminate bar (48bf293).

## What the idempotent mode changes (and the gaps)
1. **The Restoring badge stays dark**: the idempotent restore branch emits no
   "loading conv=... from the SSD tier" line (the legacy branch does; the park path's
   "unloading" line is unchanged, so Unloading still works).
2. **Job stops are invisible**: "the load of conv=... stopped at N of M payload bytes;
   the entry stays on the SSD tier and the next switch continues it" is not parsed.
   A stopped job (the mode's core state) shows nowhere.
3. **The loader's RAM is invisible**: a stopped job holds its parsed layers
   (`ConversationLoader::held_bytes()`); the RAM row says nothing about it.
4. **No per-job progress**: N of M bytes is exactly what a progress bar needs — the
   stop line carries it, the monitor does not read it.
5. **Failed loads**: "the load of conv=... failed (...); the entry is dropped" is not
   parsed (the legacy "could not read ... back" line is not parsed either).
6. **The mode itself is invisible**: legacy vs idempotent — the UI cannot tell.

## Options

### A — log-driven (minimal diff, consistent with the architecture)
- Engine (+1 line): the idempotent branch prints "loading conv=%08llx from the SSD
  tier" before `conv_loader.load` — the Restoring badge lights as in legacy.
- Server (+2 regexes): `JOB_STOP` ("the load of conv=(id) stopped at (N) of (M)
  payload bytes") → per-conv job state {stopped_at, total, at}; `JOB_FAILED`
  ("the load of conv=(id) failed") → error chip.  The existing SSD_READ ("read N
  tokens back ...") clears the job (a completed load).
- UI: the conversation row gets a chip "load paused: 1.2/3.4 GiB — continues on the
  next switch" with a partial progress bar; a "load failed" chip; the state label
  works again via the loading line.
- Pros: small, consistent (the log IS the monitor's source of truth, as today).
- Cons: held_bytes and the mode stay invisible; progress updates only at stop
  boundaries (loads are synchronous inside a request — inherent).

### B — structured engine status (manifest/status JSON)
- The engine exposes the loader state (jobs, progress, held_bytes) as JSON; the
  server reads it; the UI renders it.
- Pros: exact numbers, no regexes.
- Cons: an engine schema change + plumbing in the serve loop; the manifest is written
  per request, job state moves inside requests; departs from the log-driven
  architecture for one card.  Overkill here.

### C — hybrid (recommended)
- A's lines, plus:
- The per-request tiers line (generate.cpp log_tiers) grows a loader field:
  "tiers: vram=..., ram=... (N convs parked), ssd=... (M on tier), loader=K jobs/H MiB"
  — `ConversationLoader::jobs()` / `held_bytes()` are already there; the server's TIERS
  regex grows a group; the UI's RAM/SSD row shows "Loader: K jobs, H MiB".
- A mode line at start ("conversation cache: mode idempotent|legacy" next to the SSD
  tier line) → a mode badge on the card.
- Pros: everything visible (jobs, held RAM, progress, mode, live badge) with a minimal
  diff; one architecture, one source of truth.
- Cons: the tiers line is per-request — between requests the loader field is as of the
  last request.  A stopped job's own chip (from its stop line) covers the between-
  requests view, so nothing important goes stale.

## Phases (for C)
1. Engine: the loading line (idempotent branch), the mode line, the tiers loader
   field.  Live check: the badges light, the tier line carries the field.
2. Server: JOB_STOP/JOB_FAILED/MODE regexes + state; TIERS group.  Extend
   `terminal/serve/test_conv_cache_ssd_log.py` with the new lines.
3. UI: the paused/failed chips + partial progress bar, the loader field on the tiers
   row, the mode badge.
4. Live A/B: legacy mode shows as today; idempotent mode shows jobs/progress/mode.

## Open points
- The monitor polls and parses new log lines; a stopped job's chip persists until the
  next event (its own line) — accepted as the between-requests view.
- held_bytes could also appear on the RAM row ("parked + loader") — a detail for the
  UI phase.# Monitor redesign — the user's direction, refined (branch idempotent-kv)

The design below replaces options A/B/C above: two tier bars with category colours and
an SSD dialog list with per-dialog states.  The legacy crutch displays come out.

## 1. The tier bars (VRAM, RAM) — stacked, by category

Two horizontal stacked bars (the existing tiers card, reworked):

- **green — the active dialog's cache**: the KV the live conversation holds.
  VRAM: the streamed KV window (n_slots pages x layers); RAM: the live dialog's host
  copy (qsa_kv_host_bytes).
- **blue — the cache**: parked conversations (the RAM tier's entries).  VRAM has no
  parked conversations today, so the VRAM bar's blue is 0 (honest: nothing there).
- **yellow — the queued preload**: the loader's jobs (ConversationLoader: a stopped or
  in-flight load holding its parsed layers; queued[0]'s preload).  RAM only.
- **grey — everything else** (VRAM bar): weights + expert cache; free space dimmed at
  the bar's end.  The RAM bar shows the cache budget (--conversation-cache-mib):
  green + blue + yellow within it.

Data: the per-request tiers line grows the composition —
`tiers: vram=... (kv=... live), ram=... (live=..., parked=..., loader=K jobs/H MiB), ssd=...`
— all three numbers exist in the engine already (the KV window size, qsa_kv_host_bytes,
ConversationLoader::held_bytes/jobs).

## 2. The SSD card — the dialog list with states

One row per known conversation (the existing convs rows, reworked):

- id (conv=%08llx), tokens, size MiB.
- **where it is, by share (по долям)** — a small proportional bar:
  **green** = live in VRAM (the active dialog), **blue** = in RAM (parked or a loader
  job's parsed layers), **grey** = on SSD.  A dialog with a stopped job shows its true
  split: blue N of M bytes, grey M-N (the idempotent mode's signature state).
- a chip for the live state: "preload stopped: 1.2/3.4 GiB — continues on the next
  switch" (yellow), "loading…" while a load runs, "failed" (red) on a dropped entry.
- sorted by recent activity (as today), top N rows.

Data: the existing event lines (parked/restored/spilled/read/unloaded, conv=tag) give
each dialog's state; the loader's stopped/failed lines give the split and the chip; the
tiers line gives the counts.  No new endpoint.

## 3. What comes out (the crutches)

- the RAM-gate refusals counter ("refused … ram_floor/ram_no_progress/…") — the gate
  is gone in idempotent mode;
- the prefix-restore display ("restored a prefix of N of M tokens") — the crutch is gone;
- the writer-queue displays ("queued N tokens for the SSD tier", "took N tokens back
  from the SSD writer", "RAM budget short/physical RAM admission short") — the queue
  and the forced-spill paths are legacy;
- the Restoring/Unloading state badges — replaced by the dialog list's chips (a load's
  state IS a job's state now);
- the legacy-only server state fields (refused, ssd_queued, ssd_taken, ssd_forced,
  prefix) — removed from ConvCacheLog when the legacy lines are removed.

The legacy MODE keeps its own log lines until phase 5 (deleting the crutches); the
monitor shows the idempotent view when the mode is idempotent and the legacy view is
already being removed — one card, one story.  (If both modes must be watchable at once,
the mode badge from the earlier plan stays; otherwise it goes.)

## Phases

1. Engine: the tiers line's composition (kv live / ram live+parked+loader) + the
   "continuing conv=" line when a stopped load resumes (so the list sees the resume,
   not only its completion).
2. Server: the new state (tiers composition, jobs with progress, conv rows with the
   where-split); remove the crutch fields/regexes; extend test_conv_cache_ssd_log.py.
3. UI: the two stacked bars with the legend; the dialog list with the share bars and
   chips; the crutch widgets out.
4. Live check in both modes (legacy still shows its lines until phase 5).

## Open points (asked, awaiting answers)

- The VRAM bar: weights+expert as grey, or conversation-cache parts only?
- The RAM bar: the cache budget (--conversation-cache-mib) as the bar's full width,
  or the machine's RAM?
- The dialog list: how many rows (today: 8)?
- Keep a mode badge (legacy vs idempotent) or not?