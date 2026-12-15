# Conversation-cache parking rework plan

Status: proposal. Fork: `xxade/Strata` (parent `Niko1221/Strata`), working clone on
10.0.1.5 at `/home/ubuntu/strata-fork`, engine 0.1.79 / Control 0.1.80 as the base.

Measured on the target box (RTX 3060 12 GiB, ~16 GiB host RAM, GSQ-RCO IQ3_XXS,
`--max-context 229376`/`262144`, KV int8, floor 128 MiB): A-B-C cycling of
220–250k-token conversations re-prefills every switch (~130–150 s per switch),
even though the snapshot is only ~3.3–3.6 GiB and an SSD round trip of that size
is 1–3 s. The parking logic throws the whole prompt read away instead of falling
back to the SSD tier or waiting for RAM to come back.

## 1. How the current mechanism works (code map)

Park path — `engine/src/program/generate.cpp`, `park_source()` (~15460–15770):

1. Minimum-tokens gate (15473). Short conversations are never parked.
2. `drop_superseded` in RAM tier and SSD tier (~15484–15505).
3. `conversation_snapshot_bytes()` estimate (~15560–15585).
4. **RAM-budget gate**: `conversations.make_room(estimate, held)`
   (`engine/include/strata/core/conversation_cache.hpp:501`). Refuses when
   `incoming > budget_ - held`, or when pinned/guarded entries block the budget.
   On refusal: `skip parking (snapshot %zu MiB exceeds available budget)`
   (15594) — **no SSD fallback, the snapshot is never captured**.
5. **Physical-RAM gate**: `conversation_memory_admit(MemAvailable, additional,
   floor)` (15618, `engine/include/strata/core/conversation_memory.hpp:143`).
   Recovery order: shrink park pools → `release_free_heap()` → `evict_for_ram()`
   (15633) which evicts oldest parked entries, each followed by a **synchronous**
   `spill_writer->wait_idle()`. On refusal: `skip parking (physical RAM admission;
   ...)` (15660) — again **no SSD fallback**.
6. Capture: `conversation_snapshot_save()` allocates the full image in RAM (~15700).
7. Post-capture floor check (15721). **Only here** does an SSD fallback exist:
   `spill_put(image, "the RAM floor after the capture")` writes the captured image
   to the SSD tier and frees it (15723).
8. `conversations.put()` — RAM tier admission done.

Restore path — `generate.cpp` (~21440–21520):

- RAM tier: `conversations.best()/take()` — 0.3 s for a 250k snapshot.
- SSD tier: `spill.best()` → `spill.take_serial()` reads the **whole** image into
  RAM, gated by `conversation_memory_admit(..., floor)` (21502). On refusal:
  `spill.drop_serial()` → **full re-prefill**. All-or-nothing: no partial prefix
  restore, no overlap of the SSD read with prefill compute.

Swap accounting — `generate.cpp:21812, 21818`:

```cpp
park_current(incoming ? incoming->bytes() : 0)
```

The image being restored (`incoming`, taken from the cache) is counted as `held`
against the RAM budget **while the outgoing conversation is parked**. The budget
must therefore hold *both* the taken image and the new snapshot at once — the
"double KV cache" problem. With `--conversation-cache-mib 4096` and two 3.5 GiB
snapshots, `make_room(3566 MiB, held=3562 MiB)` can never pass:
`incoming > budget_ - held` → skip → the outgoing conversation is lost → its next
turn re-prefills from token 0.

Cost rule for the SSD tier already exists and already says "yes" for these sizes:
`SpillCost::worth()` (`conversation_spill.hpp:160`): re-reading 250k tokens
(~150 s at 1700 tok/s) vs a 3.5 GiB SSD round trip (~2–4 s). The rule is only
consulted on paths 7, never on paths 4/5.

## 2. Root causes

1. **Budget double-counting** — `held` (a taken image whose buffers become the
   live session's buffers) is charged against the budget for the outgoing park.
2. **Budget refusal is treated as total refusal** — no fallback to the SSD tier
   even though the tier is enabled and the cost rule pays.
3. **Physical-RAM refusal discards the capture** without trying `spill_put`.
4. **SSD read is all-or-nothing** — a few hundred MiB short of RAM drops the
   entry and re-prefills everything.
5. **Synchronous eviction** — `wait_idle()` inside `evict_for_ram` stalls the
   request instead of overlapping the write with the capture.

## 3. Goal

- A conversation that was parked **once** never re-prefills while its SSD entry
  exists. Worst case per switch = SSD round trip (1–3 s), not 150 s.
- Peak RAM for the cache = **one** snapshot + the active session's KV, never two.
- SSD reads overlap prefill compute; eviction writes overlap capture.

## 4. Changes

### P1 — "Park it somewhere": budget/RAM refusal falls back to the SSD tier

Smallest change, biggest win. In `park_source()`, when `make_room()` or the
physical-RAM gate refuses **and** `spill.enabled()` **and** `spill_cost.worth()`:

- capture the snapshot anyway (the temporary spike is exactly what path 7 already
  does today — the post-capture floor check permits capture-then-spill), then
  `spill_put(image, "RAM budget short")` and return true;
- if even the capture does not fit (`MemAvailable < estimate + floor`), skip as
  today, but log the SSD-tier alternative that was considered.

New log line: `parked %zu tokens to the SSD tier (%s); on SSD %zu, %llu MiB`.
Counter: `strata:conversation_cache_ssd_parks_total` (Control parses it in
`serve/server.py` ConvCacheLog).

Effect on A-B-C at 252k: every conversation lands on SSD at worst; every restore
is a 1–3 s SSD read instead of a 150 s re-prefill. A-B-C "works" on day one,
before any of the other phases.

### P2 — Fix the `held` double-count

In the non-exchange park paths (21812/21818) the taken image's buffers **become**
the restored session's buffers — they are not extra RAM. Pass `held = 0` there,
or charge `held` only in the exchange window where the image genuinely is
duplicated (`ConversationSwap::swapped`, 21770–21790, which uses `can_fit` +
`put_exchanged` and is already accounted). Verify buffer lifetimes in
`conversation_copy.hpp` / the swap code first; keep `held > 0` only where the
bytes are truly resident twice.

Effect: restoring A and parking B needs one snapshot's worth of budget, not two.
With `--conversation-cache-mib 4096` a single 3.5 GiB snapshot fits; A-B-C stays
in the RAM tier entirely.

### P3 — Evict-first, single large slot

- New policy knob `--conversation-cache-large-mib` (default: `budget/2`):
  an entry larger than the knob never stays in the RAM tier when a second large
  conversation is live — it is handed to `BackgroundWriter` (already exists,
  `conversation_spill.hpp:707`) **before** the new snapshot is captured, so the
  RAM peak stays at one large snapshot. This is the user-visible "wait for the
  old dialogue to unload, then load the new one" semantics, without a full stall:
  the write is async, the capture waits only on `MemAvailable`, not on the writer.
- Make `evict_for_ram()`'s per-victim `wait_idle()` wait only for victims whose
  memory is needed *now*; victims already queued stay async.

### P4 — Partial / streamed SSD restore

When the SSD read's RAM admission fails (21502), do not `drop_serial`:

1. Compute the largest restorable prefix: `k = MemAvailable - floor - session
   overhead`, truncated down to the deepest checkpoint boundary ≤ `k` (snapshots
   store a checkpoint grid — `conversation_snapshot.hpp`).
2. Restore `[0, k)` from SSD; prefill `[k, n)` — the engine already reads from a
   checkpoint (`rd_from`, turn-checkpoint path at 21300+), so this reuses the
   existing partial-read machinery.
3. Overlap: read the next SSD chunk on a background thread (sequential file,
   `pread` + double buffer) while the GPU prefills the current chunk. The read is
   ~2–4 GB/s on NVMe; prefill of the tail is ~1700 tok/s ≈ 22 MB/s of KV — the
   overlap hides the whole I/O.

Effect: even in the worst RAM moment, a switch costs the tail prefill only, and
the SSD entry survives instead of being dropped.

### P5 — Observability and tests

- Engine unit tests (`engine/src/core/conversation_cache_test.cpp`,
  `conversation_spill_test.cpp`, `conversation_memory_test.cpp`):
  `make_room` with `held`; park-source fallback when budget refuses; partial
  restore truncation at checkpoint boundaries.
- `terminal/tools/park_skip_test.py` updated: a budget refusal with the SSD tier
  on must produce an SSD park, not a skip.
- Control side (`serve/server.py`): parse the new SSD-park line; Monitor shows
  `on SSD` count next to `parked`.

## 5. Build and test loop on 10.0.1.5

- Fork clone: `/home/ubuntu/strata-fork` (`xxade/Strata`, shallow).
- **Fast loop (no GPU, no model)**: `cmake --preset cpu-check` in `engine/`
  builds the conversation-cache and park-pool tests (cmake 4.2.3 + ninja are
  installed on the host). `ctest` runs them. This is the iteration loop for
  P1/P2/P3 — all of them live in host-RAM code paths.
- **Full engine**: `VARIANT=cuda13 SHAPE=q4_lite tools/packaging/build_cuda_linux.sh`
  needs CUDA toolkit 13 on PATH (`nvcc`) and a python venv with
  `requirements-build.txt`; RTX 3060 is sm_86, covered by the default arch list
  `75;86;89;120`. Install the toolkit when P4 lands (kernel-adjacent changes
  need the GPU build).
- **Deploy**: package via `tools/packaging/package_engine.py`, install with
  `strata components install-file`, or swap the binary under
  `/home/ubuntu/.local/share/strata/components/shapes/q4_lite/engine/0.1.79-linux-x86_64-cuda-cuda13/`
  (backup first) and restart profile `launch-gsq-iq3_xxs-256k`.
- **Acceptance**: `/tmp/ctx256.py` A-B-C at ~252k: every restore wall ≤ 5 s,
  `reused ≈ prompt_n`, and no `skip parking` line without an SSD fallback note.

## 6. Risks and mitigation

- **P1 capture spike**: capturing 3.5 GiB when `MemAvailable` is already below
  it can OOM. Mitigate: check `MemAvailable ≥ estimate + floor` before capture;
  if not, fall to P3's async-flush-then-capture, and only skip when even that
  fails. `bad_alloc` is already caught (15745) — keep that as the last resort.
- **P2 semantics**: `held` exists for the exchange window; removing it everywhere
  would under-count. Change only the two non-exchange call sites and add a unit
  test that pins the accounting.
- **P4 truncation**: restoring a KV prefix that does not end at a checkpoint
  boundary produces wrong logits. Truncate only at grid checkpoints; run
  `conversation_validation_test` and the parity tools
  (`terminal/tools/conversation_cache_parity.py`, `conversation_restore_speed.py`).
- **Upstream shape**: keep each change behind an env/CLI flag
  (`STRATA_PARK_SSD_FALLBACK`, `--conversation-cache-large-mib`) with today's
  behavior as default, so the fork stays mergeable and the changes are PR-able.

## 7. Rollout order

1. **P1 + P2** — one engine-only change + unit tests. Immediate: A-B-C stops
   re-prefilling on this box (SSD round trip instead of 150 s prefill), and the
   RAM tier alone can hold the swap at 224k.
2. **P3** — single-large-slot policy; RAM peak bounded, no synchronous stalls.
3. **P4** — streamed partial restore; the largest piece, needs the CUDA build
   and GPU validation.

## Live results (2026-12-14, engine 0.1.79.1 = P1+P2)

Production profile launch-gsq-iq3_xxs-256k: max-context 229376, cache-mib 2048,
spill-mib 32768 + persist. A-B-C switching at ~220k tokens (snapshot ~3125 MiB,
above the 2048 MiB RAM budget, so every park goes through the new force_ssd path).

| step | wall | prompt_n | reused |
|---|---|---|---|
| A1 full prefill | 126.4 s | 217860 | 0 |
| B1 full prefill (parks A) | 128.7 s | 217627 | 0 |
| A2 restore from SSD | **4.1 s** | 5 | **217855** |
| B2 restore from SSD | **3.6 s** | 5 | **217622** |
| C1 full prefill (parks B) | 132.2 s | 218011 | 0 |
| A3 restore after C | 15.5 s | 5 | 217855 |
| B3 restore after C | 17.7 s | 5 | 217622 |

- Every park logged `RAM budget short ... capturing it for the SSD tier` then
  `spilled ... (the RAM gates refused; on the SSD tier)`; zero bare `skip parking`
  for the big snapshots. Restores read back `reused ~= prompt_n` (5-token chat
  template suffix is the only diff): no re-prefill.
- SSD read-back 1.4-2.4 s; spill writes 1.3 s when the disk was idle, but
  13.3-14.4 s when the outgoing conversation's park had to wait for the writer
  queue - that blocking wait is what makes A3/B3 slower than A2/B2, and it is the
  P3 target (async flush / one big slot).
- MTP (spec 3) and vision unaffected; decode ~70 tok/s throughout; no errors in
  the engine log. Spill tier lives on the NVMe (/mnt/strata/conversation-spill),
  9.2 GiB used of the 32 GiB cap, 60 GiB free on the volume.

Speedup for a switched-away long conversation: ~30x (4.1 s vs 126.4 s), worst
observed case ~8x (15.5 s). Before the patch these restores were full re-prefills.

## P3 live results (2026-12-14, engine 0.1.79.1 + P3)

P3: a park the RAM gates refused goes to the BackgroundWriter, so the request does not
wait for the SSD write. Verified on the same profile, cold conversations (fresh seeds),
~220k tokens each:

| step | wall | prompt_n | reused | what happened |
|---|---|---|---|---|
| A1 full prefill | 126.5 s | 217792 | 0 | cold prefill at ~1722 tok/s |
| B1 full prefill | 126.9 s | 217612 | 0 | A parked: `queued ... for the SSD tier; the request does not wait for the disk` |
| A2 restore | **1.0 s** | 5 | 217787 | A's write finished during B1's prefill; taken back from the writer, no disk read |
| B2 restore | 22.2 s | 5 | 217607 | B restored while its own write was still in flight: the one honest wait (the write, ~20 s on a contended disk) |
| C1 full prefill | 126.7 s | 217611 | 0 | B parked async again |
| A3 restore | **0.9 s** | 5 | 217787 | taken back from the writer |
| B3 restore | 3.8 s | 5 | 217607 | SSD read-back ~2.4 s |

- The async path is visible in the log: `queued N tokens for the SSD tier ...; the request
  does not wait for the disk` (7x), `spilled ... (parked, written in the background)` (7x),
  `took N tokens back from the SSD writer, still in RAM` (3x).
- The remaining slow case (B2, 22.2 s) is a conversation asked back while its own background
  write has not finished: the RAM copy is the only complete one, so the restore waits for the
  write. In real use (a person typing the next message) the write is long done; the test hits
  it by sending requests back to back.
- Warm run (same seeds as the P1+P2 run): every switch restored in 2.0-8.7 s because the three
  conversations survived the engine restart - `3 conversations adopted from the last run,
  9376 MiB` - the SSD tier's persist works across restarts.
- Monitor (Control 0.1.80, patched): the Conversation cache card now shows the SSD tier -
  `SSD tier: 6 on disk, 18.3 of 32.0 GB`, `Last disk write: 217,792 tokens in 23.1 s`,
  `Last disk read: 217,612 tokens back in 2.4 s`, and `Parked / restored: 2 / 11 · 13 to SSD`.
  The server parses the engine's SSD-tier lines (spilled / read back / queued / taken back /
  refused / failed); serve/test_conv_cache_ssd_log.py covers them (18 tests green).

Speedup vs the pre-patch world (restore = full re-prefill, ~126 s): typical 0.9-4 s (~30-120x),
worst observed 22.2 s (~6x). P4 (streamed partial restore) would only help the B2-shaped case
and the read side; the write side is now off the request path.

## P4 plan — streamed / partial restore (prefix restore + tail re-prefill)

### What it is

Today the SSD tier is all-or-nothing: `spill.take_serial` reads the WHOLE entry (3.1 GiB at
220k) into RAM under the `limits.admit` preflight; if the host cannot admit it (or the read
fails), the entry is `drop_serial`ed and the request re-prefills the whole prompt (~126 s).
Partial restore means: read and place the LONGEST PREFIX of the snapshot that the RAM gate
admits (or that survives a read error), resume the session at that prefix, and re-prefill only
the missing TAIL (cost proportional to the tail, ~1720 tok/s here). Streaming part: the read
walks the payload part by part (the file's own layout) instead of materializing the whole
image first, so peak RAM is bounded by what is placed, not by the file size.

### Why the format already allows it (no v2 needed for the main win)

- The payload is row-structured per K/V layer, five parts each (k, v, k_scale, v_scale, pooled;
  `SessionKvSource`, conversation_file.hpp:180); a prefix of N tokens is the first N rows of
  every part -> plain truncated `pread` (`RawFile::read_at`, conversation_file.cpp:409).
- `SessionReadLimits` already bounds every part per layer (`max_kv_bytes`) and the token counts
  (`max_tokens`); today those bounds REFUSE an oversized file - the prefix read reuses them as
  "truncate instead of refuse".
- The resume machinery exists: the restored image goes through the same prefix-match logic
  (`conversation_image_prefix`, "this prompt starts with N of them") and the session resumes at
  N, re-prefilling the rest like any continuation. Checkpoints deeper than N are dropped from
  the partial image (they are resume points the tail re-prefill rebuilds).
- Whole reads of v1 files stay as they are; P4 only adds a path, never breaks adoption.

### Phases

**P4a - prefix read (CPU, testable without GPU).**
`session_file_read_prefix(path, id, max_tokens, limits, image, error)` in
conversation_file.{hpp,cpp}: parse header+directory, then read each part truncated to the rows
covering max_tokens; build the SavedConversation with live state and checkpoints <= max_tokens.
Unit tests in conversation_file_test / conversation_spill_test: prefix(N) == read-whole then
truncate, for N across part boundaries; a truncated file's checksums/limits behave.

**P4b - the restore path (generate.cpp ~21520-21560).**
Before `take_serial`: solve for the largest N the admit gate allows (bytes(N) is linear in N:
one admission check, then read). Call `read_prefix`; on success the image covers N tokens and the
existing flow continues (prefix match, resume, tail re-prefill). On read failure at part k: keep
the parts below k (their coverage), re-prefill the rest. Log:
`restored prefix N of M tokens (RAM admitted X MiB of Y), re-prefilling T`. New CLI knob
`--conversation-restore-mib` (0 = whole, as today) so the partial path is operator-settable and
testable.

**P4c - streaming placement (optional, peak-RAM win).**
Place each part into the KV pool as it arrives instead of after the whole read; needs the pool's
incremental-block API (the "KV streaming" reader already feeds blocks incrementally). Deferred:
the truncated read of P4a already removes the whole-image peak in the tight-RAM case.

**P4d - GPU validation.**
Full CUDA build; A-B-C at 220k with `--conversation-restore-mib` set below the snapshot:
greedy (temperature=0) outputs of partial vs whole restore must be IDENTICAL token for token;
wall time = read (1-2 s) + tail re-prefill (proportional). Also the failure-injection test:
truncate the file mid-part, expect prefix restore + tail re-prefill, no crash, no drop.

### Expected numbers

- Host RAM tight (the 31 GiB box with the engine resident): today 126 s re-prefill; with P4,
  e.g. 90% admitted -> ~13 s tail, 60% admitted -> ~51 s tail. Strictly better than 126 s.
- Normal case (whole entry admitted): unchanged - P4 only kicks in when the whole read is
  refused or fails.
- The B2-shaped case (restore while its own write is in flight) is NOT P4's: that wait is the
  write side, already off the request path since P3; a restore cannot avoid waiting for the only
  complete copy.

### Risks

- generate.cpp is the 20k-line program file; the change is confined to the SSD restore branch
  and reuses the resume/prefix-match logic rather than inventing session surgery.
- max_context and the RAM gates must still bound the tail re-prefill (it is the normal prefill
  path, so they do).
- Old v1 entries: readable whole (today) and prefix (P4a) - same layout, no migration.
- Rollback: the knob defaults to whole-restore; deleting the knob returns exactly today's code
  path.

## P4 live results (2026-12-15, engine 0.1.79.1 + P4a..P4d)

Partial restore is on and verified end to end. The pieces, in the order they were built:

- **P4a** `session_file_read_prefix`: the longest prefix of a session file a checkpoint at or below
  `max_tokens` covers; the K/V parts are walked by their size fields and read truncated (two-pass:
  sizes, RAM admit, reads). conversation_file_prefix_test: 21 checks.
- **P4b** `--conversation-restore-mib N` caps the restore read; an entry over the cap, or a whole read the
  RAM gate refuses, goes through the prefix path; the entry stays on the SSD for a later whole read.
- **P4b-2** the writer take-back honours the cap and a tight host (it used to pin the whole image in RAM
  before the SSD branch ever ran).
- **read_at + O_DIRECT**: unaligned random reads fell off an O_DIRECT file with EINVAL; read_at now leaves
  direct like read_some (found with a standalone probe on a real spill file).
- **P4c** the prefix restore resumes at the prefix: `taken` gets the prefix coverage (not the entry's token
  count) and the chosen checkpoint stays in the chain (the session restore looks the resume point up in it;
  erasing it made `checkpoint_restore` fail and took the engine down).
- **P4d** the prefix coverage is read BEFORE `incoming.emplace(std::move(image))` - after the move the id
  list is empty and the restore resumed at 0 (full re-prefill).

Live, same profile, ~220k conversations, `--conversation-restore-mib 2800` (cap = 83% of a 3125 MiB entry,
so every restore is a prefix restore):

| step | wall | prompt_n (tail) | reused (prefix) |
|---|---|---|---|
| A1 | 27.7 s | 36251 | 181350 |
| B1 | 27.8 s | 36272 | 181530 |
| A2 | 27.9 s | 36251 | 181350 |
| B2 | 27.6 s | 36272 | 181530 |
| C1 | 28.0 s | 36362 | 181575 |
| A3 | 27.7 s | 36251 | 181350 |
| B3 | 27.9 s | 36272 | 181530 |

Every switch reads back the ~181k prefix from the SSD in ~2 s and re-prefills only the ~36k tail
(~1300 tok/s) - 28 s total against 126-128 s for a full re-prefill (4.5x), and the entry stays whole on the
SSD. With the production config (no cap, host RAM free) the whole read wins and stays at 2.6 s
(reused=217596, verified after removing the cap). The prefix path is the insurance for a tight host: it
turns a would-be 126 s re-prefill (or a dropped entry) into a bounded tail re-prefill.

## P5 + production config (2026-12-15)

Config now: `--max-context 262144` (256k), `--conversation-cache-mib 6148`, `--conversation-cache-min-free-mib 1024`,
slots 8, spill 32768 + persist. At 256k a snapshot is ~3.5 GiB (14.2 MiB per 1k tokens), the live host-KV
~10.5 MiB per 1k tokens, so the 6 GiB RAM tier holds one 256k conversation without touching the SSD tier.

256k cycle (seeds 4242/5353): A1 cold 147.3 s (247551 tokens), B1 cold 148.3 s, A2 restore from RAM
**1.4 s** (reused 247546); tiers after: `ram=6395 MiB (1 convs parked), ssd=0`.

**P5 (load-time eviction).** The restore gate is pass/fail on free RAM; before P5 a refusal kept the entry and
fell back to the prefix path. P5 first asks the RAM tier to move its oldest snapshots to the SSD tier
(`conversations.make_room(image_bytes, 0)`: the evict sink writes them in the background, off the request's
path), then reads the requested image whole. An evicted conversation reads back from the SSD in a few seconds
when it is asked for, so the swap costs one round trip each way instead of a prefix + tail re-prefill.

Live proof (seeds 6161/7272/8383, then A again): A, B, C cold-prefilled (~147 s each; B parked A to RAM, then
C's park evicted A to SSD); the final `A_P5_restore` found RAM held by B's snapshot + live C's KV, so a whole
read would have been refused: P5 evicted B (`spilled 247770 ... conv=4c91ec44`, background), read A whole
(`read 247581 tokens back in 2159.3 ms`), wall **4.0 s**, reused 247576, `parked=0` after.

Limits of "no disk at all" on this 31 GiB box with the engine resident (~22 GiB): ~1-2 parked conversations at
256k, ~3-4 at 128k, more at 32-64k (slots 8 cap). Beyond that the SSD tier takes over gracefully (async write,
2-5 s whole restore, prefix fallback).
