"""The Monitor's Memory State card reads the strata engine's conversation-cache lines: the SSD tier's start line,
its writes and reads back, the per-request tiers line with the Memory State section (docs/MONITOR_IDEMPOTENT_PLAN.md)
and the idempotent mode's loader jobs (docs/IDEMPOTENT_CACHE_MODE.md).  The legacy crutch lines (the RAM-gate
refusals, the prefix restore, the writer queue) are no longer parsed."""
import tempfile
import unittest
from pathlib import Path

from serve.server import ConvCacheLog
from serve.server_parts.engines import conversation_cache_view

SSD_ON = ("strata serve: conversation cache: SSD tier in /mnt/strata/conversation-spill/fp-abc, up to 32768 MiB, "
          "0 folders of other models or ended engines removed, kept across restarts: 0 conversations adopted "
          "from the last run, 0 MiB\n")
SPILL = ("strata serve: conversation cache: spilled 217860 tokens to the SSD tier (the RAM gates refused; on the "
         "SSD tier) in 1266.3 ms; on SSD 1, 3125 MiB\n")
SPILL_BG = ("strata serve: conversation cache: spilled 218011 tokens to the SSD tier (parked, written in the "
            "background) in 13301.9 ms; on SSD 3, 9376 MiB\n")
READ = ("strata serve: conversation cache: read 217860 tokens back from the SSD tier in 1599.4 ms (this prompt "
        "starts with 217855 of them); on SSD 1, 3125 MiB\n")
FAILED = "strata serve: conversation cache: could not spill 217860 tokens to the SSD tier (disk full): no space left\n"
NO_TIER = "strata serve: conversation cache: no SSD tier: the disk is not writable\n"
TIER = ("strata serve: conversation cache: tiers: vram=4096 MiB, ram=3291 MiB (2 convs parked), "
        "ssd=9376 MiB (3 on tier), mem: vram_total=12884901888 vram_free=1073741824 weights=7087640576 "
        "experts=3221225472 kv_live=2147483648, ram_total=32212254720 ram_avail=7516192768 host_live=3623878656 "
        "parked=4294967296 loader=1 jobs 512 MiB\n")
JOB_STOP = ("strata serve: conversation cache: the load of conv=abcd1234 stopped at 1073741824 of 3221225472 "
            "payload bytes (not enough RAM for the next part); the entry stays on the SSD tier and the next "
            "switch continues it\n")
JOB_CONT = ("strata serve: conversation cache: continuing conv=abcd1234 from the SSD tier (1073741824 of "
            "3221225472 payload bytes already in RAM; the load continues from there)\n")
JOB_FAIL = ("strata serve: conversation cache: the load of conv=abcd1234 failed (session file: payload checksum "
            "mismatch); the entry is dropped and the prompt is read again\n")


class SsdTierLog(unittest.TestCase):
    """The strata engine's own conversation-cache lines, through ConvCacheLog and the Monitor's view."""

    def poll_lines(self, *lines):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "strata.log"
            log.write_text("".join(lines), encoding="utf-8")
            return ConvCacheLog().poll(str(log), 0)

    def test_the_tier_start_line_says_it_is_on_and_its_cap(self):
        st = self.poll_lines(SSD_ON)
        self.assertTrue(st["ssd_on"])
        self.assertEqual(st["ssd_cap_mib"], 32768)

    def test_a_write_counts_and_is_the_last_one(self):
        st = self.poll_lines(SSD_ON, SPILL)
        self.assertEqual(st["ssd_writes"], 1)
        self.assertEqual((st["ssd_count"], st["ssd_mib"]), (1, 3125))
        w = st["last_ssd_write"]
        self.assertEqual((w["tokens"], w["ms"]), (217860, 1266.3))
        self.assertIn("RAM gates refused", w["why"])

    def test_the_background_writer_s_write_counts_too(self):
        st = self.poll_lines(SSD_ON, SPILL, SPILL_BG)
        self.assertEqual(st["ssd_writes"], 2)
        self.assertEqual(st["ssd_count"], 3)
        self.assertIn("background", st["last_ssd_write"]["why"])

    def test_a_read_back_counts_and_records_its_reuse(self):
        st = self.poll_lines(SSD_ON, SPILL, READ)
        self.assertEqual(st["ssd_reads"], 1)
        self.assertEqual((st["ssd_count"], st["ssd_mib"]), (1, 3125))
        r = st["last_ssd_read"]
        self.assertEqual((r["tokens"], r["reused"]), (217860, 217855))

    def test_a_failed_write_counts(self):
        st = self.poll_lines(FAILED)
        self.assertEqual(st["ssd_failed"], 1)

    def test_the_legacy_crutch_lines_are_ignored(self):
        # the writer queue, the forced spill and the writer take-back: no state for them any more
        QUEUE = ("strata serve: conversation cache: queued 218011 tokens for the SSD tier (the RAM gates refused; "
                 "on the SSD tier); the request does not wait for the disk\n")
        FORCED = ("strata serve: conversation cache: RAM budget short for a 3125 MiB snapshot; capturing it for "
                  "the SSD tier\n")
        TAKEN = ("strata serve: conversation cache: took 217855 tokens back from the SSD writer, still in RAM, "
                 "in 230.0 ms (this prompt starts with 217855 of them)\n")
        st = self.poll_lines(QUEUE, FORCED, TAKEN)
        self.assertNotIn("ssd_queued", st)
        self.assertNotIn("ssd_taken", st)
        self.assertNotIn("ssd_forced", st)
        self.assertNotIn("refused", st)

    def test_the_adopted_count_feeds_the_card(self):
        ADOPT = ("strata serve: conversation cache: SSD tier in /mnt/strata/conversation-spill/fp-abc, up to 32768 MiB, "
                 "kept across restarts: 6 conversations adopted from the last run, 18746 MiB\n")
        st = self.poll_lines(ADOPT)
        self.assertTrue(st["ssd_on"])
        self.assertEqual(st["ssd_cap_mib"], 32768)
        self.assertEqual((st["ssd_count"], st["ssd_mib"]), (6, 18746))

    def test_the_tiers_line_feeds_the_stacked_bar(self):
        st = self.poll_lines(TIER)
        self.assertEqual((st["tiers_vram_mib"], st["tiers_ram_mib"], st["tiers_ram_convs"]), (4096, 3291, 2))
        self.assertEqual((st["tiers_ssd_mib"], st["tiers_ssd_convs"]), (9376, 3))
        self.assertIsNotNone(st["tiers_at"])

    def test_the_mem_section_feeds_the_memory_state_card(self):
        st = self.poll_lines(TIER)
        mem = st["mem"]
        self.assertIsNotNone(mem)
        self.assertEqual(mem["vram_total"], 12884901888)
        self.assertEqual(mem["vram_free"], 1073741824)
        self.assertEqual(mem["weights"], 7087640576)
        self.assertEqual(mem["experts"], 3221225472)
        self.assertEqual(mem["kv_live"], 2147483648)
        self.assertEqual(mem["ram_total"], 32212254720)
        self.assertEqual(mem["ram_avail"], 7516192768)
        self.assertEqual(mem["host_live"], 3623878656)
        self.assertEqual(mem["parked"], 4294967296)
        self.assertEqual((mem["loader_jobs"], mem["loader_mib"]), (1, 512))

    def test_a_stopped_job_keeps_its_progress(self):
        st = self.poll_lines(JOB_STOP)
        job = st["jobs"]["abcd1234"]
        self.assertEqual((job["state"], job["progress"], job["total"]), ("stopped", 1073741824, 3221225472))

    def test_a_continuing_job_marks_the_resume(self):
        st = self.poll_lines(JOB_STOP, JOB_CONT)
        self.assertEqual(st["jobs"]["abcd1234"]["state"], "continuing")

    def test_a_completed_read_clears_the_job(self):
        DONE = ("strata serve: conversation cache: read 217520 tokens back from the SSD tier in 100.0 ms "
                "(this prompt starts with 217515 of them); on SSD 1, 3125 MiB; conv=abcd1234\n")
        st = self.poll_lines(JOB_STOP, DONE)
        self.assertNotIn("abcd1234", st["jobs"])

    def test_a_failed_job_is_recorded(self):
        st = self.poll_lines(JOB_FAIL)
        self.assertEqual(st["jobs"]["abcd1234"]["state"], "failed")

    def test_conversations_are_tracked_with_direction(self):
        PARK = ("strata serve: conversation cache: parked 217520 tokens in 12.0 ms; parked=1 bytes=3271557120 "
                "evictions=0 snapshot_bytes=3271557120 reused_kv_bytes=0 conv=abcd1234\n")
        SPILL2 = ("strata serve: conversation cache: spilled 217520 tokens to the SSD tier (the RAM gates refused; "
                  "on the SSD tier) in 1266.3 ms; on SSD 1, 3125 MiB; size=3125 MiB conv=abcd1234\n")
        READ2 = ("strata serve: conversation cache: read 217520 tokens back from the SSD tier in 1599.4 ms "
                 "(this prompt starts with 217515 of them); on SSD 1, 3125 MiB; conv=abcd1234\n")
        st = self.poll_lines(PARK)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["event"]), ("ram", "unload"))
        self.assertEqual(st["convs"]["abcd1234"]["mib"], 3271557120 >> 20)
        st = self.poll_lines(SPILL2)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["mib"]), ("ssd", 3125))
        st = self.poll_lines(READ2)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["event"]), ("live", "load"))

    def test_a_ram_restore_updates_the_conversation_row(self):
        RESTORED = ("strata serve: conversation cache: restored 217520 tokens (checkpoint) in 12.0 ms; "
                    "parked=1 bytes=3271557120; conv=abcd1234\n")
        st = self.poll_lines(RESTORED)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["event"]), ("live", "load"))
        self.assertEqual(st["restores"], 1)

    def test_the_row_keeps_the_longest_known_length_and_size(self):
        # an event names a resume point or a park length, not the dialog's length: the row shows the most
        # the engine ever said, and a size-less event does not erase the size
        PARK = ("strata serve: conversation cache: parked 217520 tokens in 12.0 ms; parked=1 bytes=3271557120 "
                "evictions=0 snapshot_bytes=3271557120 reused_kv_bytes=0 conv=abcd1234\n")
        RESUME = ("strata serve: conversation cache: restored 100000 tokens (checkpoint) in 5.0 ms; "
                  "parked=1 bytes=3271557120; conv=abcd1234\n")
        st = self.poll_lines(PARK, RESUME)
        self.assertEqual(st["convs"]["abcd1234"]["tokens"], 217520)
        self.assertEqual(st["convs"]["abcd1234"]["mib"], 3271557120 >> 20)
        st = self.poll_lines(RESUME, PARK)
        self.assertEqual(st["convs"]["abcd1234"]["tokens"], 217520)

    def test_cache_op_tracks_loading_and_unloading(self):
        LOAD = "strata serve: conversation cache: loading conv=abcd1234 from the SSD tier\n"
        UNL = "strata serve: conversation cache: unloading conv=7657a008 to the SSD tier\n"
        DONE = ("strata serve: conversation cache: read 217520 tokens back from the SSD tier in 100.0 ms "
                "(this prompt starts with 217515 of them); on SSD 1, 3125 MiB; conv=abcd1234\n")
        st = self.poll_lines(LOAD)
        self.assertEqual(st["cache_op"]["op"], "loading")
        self.assertEqual(st["cache_op"]["conv"], "abcd1234")
        st = self.poll_lines(LOAD, UNL)
        self.assertEqual(st["cache_op"]["op"], "unloading")
        st = self.poll_lines(LOAD, DONE)
        self.assertIsNone(st["cache_op"])

    def test_no_tier_line_turns_the_card_off(self):
        st = self.poll_lines(SSD_ON, NO_TIER)
        self.assertFalse(st["ssd_on"])

    def test_ssd_lines_do_not_disturb_the_ram_counters(self):
        st = self.poll_lines(SSD_ON, SPILL, READ)
        self.assertEqual((st["parks"], st["restores"]), (0, 0))   # a spilled park is not a RAM park

    def test_the_view_carries_the_ssd_fields(self):
        st = self.poll_lines(SSD_ON, SPILL, READ)
        view = conversation_cache_view({"conversation_cache_mib": 2048}, [], {}, st)
        self.assertTrue(view["ssd_on"])
        self.assertEqual(view["ssd_writes"], 1)
        self.assertIsNotNone(view["last_ssd_read"])
        self.assertEqual(view["budget_mib"], 2048)


if __name__ == "__main__":
    unittest.main()