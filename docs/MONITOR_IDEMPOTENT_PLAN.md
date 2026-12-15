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
  UI phase.