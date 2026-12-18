import json
from pathlib import Path
import tempfile
import unittest

import numpy as np

from models import sha256
from prepare_audio import prepare
from scoring import (
    SOURCE_SR, f1, gates, note_counts, notes_in_span, phrase_audio, pitch_stats, proxy_notes, regressions, summarize,
)


class ScoringTest(unittest.TestCase):
    def test_prepare_preserves_reference_and_checks_source_and_fixture_hashes(self):
        with tempfile.TemporaryDirectory() as directory:
            data = Path(directory)
            source = data / "original vocal.mp3"
            source.write_bytes(b"synthetic MP3 payload")
            item = {"filename": source.name, "fixture": "melodyne.mp3", "sha256": sha256(source)}
            (data / "sources.json").write_text(json.dumps({"schema": 1, "sources": [item]}))
            reference = data / "reference.json"
            expected = {"identity": {"audio": {item["fixture"]: item["sha256"]}}}
            reference.write_text(json.dumps(expected))
            self.assertEqual(prepare(data, data), 1)
            fixture = data / "audio" / item["fixture"]
            self.assertEqual(fixture.read_bytes(), source.read_bytes())
            self.assertEqual(json.loads(reference.read_text()), expected)

            expected["identity"]["audio"][item["fixture"]] = "wrong fixture hash"
            reference.write_text(json.dumps(expected))
            with self.assertRaisesRegex(ValueError, "does not match the reference hash"):
                prepare(data, data)
            source.write_bytes(b"wrong original")
            with self.assertRaisesRegex(ValueError, "Missing original or SHA-256 mismatch"):
                prepare(data, data)

    def test_one_to_one_matching_and_split(self):
        ref = [(0.0, .4, 220)]
        est = [(0.0, .2, 220), (.2, .4, 220)]
        self.assertEqual(note_counts(ref, est), (0, 1, 2, 1, 0))
        self.assertEqual(note_counts(ref, est, offset_mode=False), (1, 1, 2, 1, 0))
        self.assertEqual(note_counts(est, ref), (0, 2, 1, 0, 1))
        self.assertEqual(note_counts(ref, [(0.050, .45, 220)])[:3], (1, 1, 1))
        self.assertEqual(note_counts(ref, [(0, .4, 440)])[0], 0)
        self.assertEqual(note_counts(ref, []), (0, 1, 0, 0, 0))

    def test_duration_cutoffs_include_exact_boundaries(self):
        self.assertEqual(notes_in_span([(.2, .5, 220)], .27, .3), [(.27, .3, 220)])
        self.assertEqual(notes_in_span([(.2, .5, 220)], .271, .3), [])
        ref = [(.1, .15, 220)]
        self.assertEqual(note_counts(ref, [(.1, .125, 220), (.125, .15, 220)])[3], 1)
        self.assertEqual(note_counts(ref, [(.1, .124, 220), (.125, .15, 220)])[3], 0)

    def test_note_and_pitch_proxies(self):
        self.assertEqual(len(proxy_notes(np.r_[np.full(12, 220.), 0, np.full(10, 220.)])), 1)
        cents, ref, est = pitch_stats(np.array([220., 0., 440.]), np.array([440., 220., 0.]))
        self.assertEqual(cents.tolist(), [1200.])
        self.assertEqual(f1(len(cents), ref, est), .5)

    def test_phrase_without_voiced_coverage(self):
        empty = np.array([])
        row = {"note": (0, 1, 0, 0, 0), "onset": 0,
               **dict.fromkeys(("raw", "tuned", "original"), (empty, 1, 0)),
               **dict.fromkeys(("raw_mix", "tuned_mix", "tuned_raw", "original_mix", "original_raw"), empty)}
        summary = summarize([row], require_coverage=False)
        self.assertEqual(summary["tuned_joint_frames"], 0)
        self.assertIsNone(summary["tuned_cents_median"])
        self.assertIsNone(summary["tuned_cents_p95"])
        self.assertIsNone(summary["tuned_mix_timbre"])
        with self.assertRaisesRegex(ValueError, "No jointly voiced frames"):
            summarize([row])

    def test_phrase_tail_clamped_to_either_source(self):
        short = np.arange(SOURCE_SR)
        long = np.arange(2 * SOURCE_SR)
        for raw, mix, expected_duration in ((short, long, .8), (long, short, .75)):
            a, b, start, end = phrase_audio(raw, mix, .6, .95, .05)
            self.assertEqual((len(a), len(b)), (round(expected_duration * SOURCE_SR),) * 2)
            self.assertEqual((a[0], b[0]), (9600, 12000))
            self.assertAlmostEqual(start, .4)
            self.assertAlmostEqual(end, .75)
        with self.assertRaisesRegex(ValueError, "Scored phrase is outside"):
            phrase_audio(long, short, .6, .96, .05)

    def test_repeated_baseline_detects_changes_in_both_directions(self):
        run = {"identity": {"schema": 1}, "aggregate": {"note_f1": .8, "tuned_cents_p95": 30., "splits": 1}}
        repeat = dict(run, aggregate=dict(run["aggregate"], tuned_cents_p95=31.))
        baseline = dict(run, gates=gates(run, repeat))
        self.assertEqual(baseline["gates"]["tuned_cents_p95"]["limit"], 34.)
        self.assertFalse(regressions(baseline, repeat))
        candidate = dict(run, aggregate={"note_f1": .78, "tuned_cents_p95": 35., "splits": 2})
        self.assertEqual(len(regressions(baseline, candidate)), 3)
        with self.assertRaises(ValueError):
            regressions(baseline, dict(run, identity={}))


if __name__ == "__main__":
    unittest.main()
