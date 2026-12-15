"""The Monitor's Conversation cache card reads the strata engine's SSD tier lines (parking rework P1/P3): the tier's
start line, a park the RAM gates refused written to disk, one read back, one queued to the background writer (P3),
one taken back while the writer still holds it, and a write that failed."""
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
QUEUE = ("strata serve: conversation cache: queued 218011 tokens for the SSD tier (the RAM gates refused; on the "
         "SSD tier); the request does not wait for the disk\n")
READ = ("strata serve: conversation cache: read 217860 tokens back from the SSD tier in 1599.4 ms (this prompt "
        "starts with 217855 of them); on SSD 1, 3125 MiB\n")
FORCED = "strata serve: conversation cache: RAM budget short for a 3125 MiB snapshot; capturing it for the SSD tier\n"
TAKEN = ("strata serve: conversation cache: took 217855 tokens back from the SSD writer, still in RAM, in 230.0 ms "
         "(this prompt starts with 217855 of them)\n")
FAILED = "strata serve: conversation cache: could not spill 217860 tokens to the SSD tier (disk full): no space left\n"
NO_TIER = "strata serve: conversation cache: no SSD tier: the disk is not writable\n"


class SsdTierLog(unittest.TestCase):
    """The strata engine's own SSD-tier lines, through ConvCacheLog and the Monitor's view."""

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

    def test_queued_forced_taken_and_failed_count_on_their_own_lines(self):
        st = self.poll_lines(FORCED, QUEUE, TAKEN, FAILED)
        self.assertEqual((st["ssd_forced"], st["ssd_queued"], st["ssd_taken"], st["ssd_failed"]), (1, 1, 1, 1))

    def test_the_adopted_count_feeds_the_card(self):
        ADOPT = ("strata serve: conversation cache: SSD tier in /mnt/strata/conversation-spill/fp-abc, up to 32768 MiB, "
                 "kept across restarts: 6 conversations adopted from the last run, 18746 MiB\n")
        st = self.poll_lines(ADOPT)
        self.assertTrue(st["ssd_on"])
        self.assertEqual(st["ssd_cap_mib"], 32768)
        self.assertEqual((st["ssd_count"], st["ssd_mib"]), (6, 18746))

    def test_the_tiers_line_feeds_the_stacked_bar(self):
        TIER = ("strata serve: conversation cache: tiers: vram=4096 MiB, ram=3291 MiB (2 convs parked), "
                "ssd=9376 MiB (3 on tier)\n")
        st = self.poll_lines(TIER)
        self.assertEqual((st["tiers_vram_mib"], st["tiers_ram_mib"], st["tiers_ram_convs"]), (4096, 3291, 2))
        self.assertEqual((st["tiers_ssd_mib"], st["tiers_ssd_convs"]), (9376, 3))
        self.assertIsNotNone(st["tiers_at"])

    def test_conversations_are_tracked_with_direction(self):
        PARK = ("strata serve: conversation cache: parked 217520 tokens in 12.0 ms; parked=1 bytes=3271557120 "
                "evictions=0 snapshot_bytes=3271557120 reused_kv_bytes=0 conv=abcd1234\n")
        SPILL = ("strata serve: conversation cache: spilled 217520 tokens to the SSD tier (the RAM gates refused; "
                 "on the SSD tier) in 1266.3 ms; on SSD 1, 3125 MiB; size=3125 MiB conv=abcd1234\n")
        READ = ("strata serve: conversation cache: read 217520 tokens back from the SSD tier in 1599.4 ms "
                "(this prompt starts with 217515 of them); on SSD 1, 3125 MiB; conv=abcd1234\n")
        st = self.poll_lines(PARK)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["event"]), ("ram", "unload"))
        self.assertEqual(st["convs"]["abcd1234"]["mib"], 3271557120 >> 20)
        st = self.poll_lines(SPILL)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["mib"]), ("ssd", 3125))
        st = self.poll_lines(READ)
        self.assertEqual((st["convs"]["abcd1234"]["where"], st["convs"]["abcd1234"]["event"]), ("live", "load"))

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
