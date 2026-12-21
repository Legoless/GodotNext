"""Run with python3 tools/ue59-real-scenes/test_compare_recordings.py."""

import json
import tempfile
import unittest
from pathlib import Path

import cv2
import numpy as np
from compare_recordings import FlickerHistory, StepHistory, compare, compare_frame_pairs


class TestRecordings(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.a, self.b = self.root / "a", self.root / "b"
        self.a.mkdir()
        self.b.mkdir()
        self.image = np.full((32, 48, 3), 75, np.uint8)

    def write(self, a, b):
        for i, (x, y) in enumerate(zip(a, b, strict=True)):
            self.assertTrue(cv2.imwrite(str(self.a / f"a-{i}.png"), x))
            self.assertTrue(cv2.imwrite(str(self.b / f"b-{i + 1}.png"), y))

    def run_pair(self, count=3):
        data = compare(self.a, self.b, count, 30, 48, 32, 18)
        json.dumps(data, allow_nan=False)
        return data

    def test_stream_matches_png_motion_with_reused_capture_buffers(self):
        rng = np.random.default_rng(59)
        patch = rng.integers(30, 160, size=(128, 160, 3), dtype=np.uint8)
        ref = [np.roll(patch, i, axis=1) for i in range(7)]
        trial = [image.copy() for image in ref]
        for i in (1, 3, 5):
            trial[i][32:96, 40:120, 2] += 90
        trial[2][8:12, 8:12] = 255
        trial[6] = trial[5]
        self.write(ref, trial)
        args = dict(spot_threshold=60, region_threshold=32, flicker_threshold=10, channel_flicker_threshold=12)
        disk = compare(self.a, self.b, 7, 30, 160, 128, 18, detail_frames=[0, 3], **args)

        def capture():
            left = np.empty_like(patch)
            right = np.empty_like(patch)
            for a, b in zip(ref, trial, strict=True):
                left[:] = a
                right[:] = b
                yield left, right

        live = compare_frame_pairs(capture(), 7, 30, 160, 128, 18, detail_frames=[0, 3], **args)
        self.assertEqual(live["repeat_candidates"], [6])
        self.assertIn(2, live["spot_candidates"])
        self.assertEqual(
            live, {k: v for k, v in disk.items() if k not in ("reference", "candidate", "input", "timing")}
        )
        json.dumps(live, allow_nan=False)

    def test_stream_rejects_bad_counts_and_pixel_formats(self):
        pair = (self.image, self.image)
        for n in (2, 4):
            with self.assertRaisesRegex(ValueError, "frames"):
                compare_frame_pairs(iter([pair] * n), 3, 30, 48, 32, 18)
        for invalid in (self.image.astype(np.float32), self.image[:, :, 0], np.zeros((32, 48, 4), np.uint8)):
            for bad in ((invalid, self.image), (self.image, invalid)):
                with self.assertRaisesRegex(ValueError, "Frame 1"):
                    compare_frame_pairs(iter([pair, bad, pair]), 3, 30, 48, 32, 18)

    def test_stream_exposes_completed_measurements_before_buffers_expire(self):
        seen = []

        def capture():
            buf = self.image.copy()
            for i in range(5):
                self.assertEqual(len(seen), max(0, i - 1))
                buf[:] = self.image
                if i == 2:
                    buf[8, 24, 2] += 128
                yield self.image, buf

        def report(record):
            self.assertEqual(record["frame"], len(seen))
            seen.append(record)

        result = compare_frame_pairs(capture(), 5, 30, 48, 32, 18, spot_threshold=96, on_measurement=report)
        self.assertEqual(seen, result["frames"])
        self.assertEqual(seen[2]["native_spots"]["excess"]["xy"], [24, 8])
        seen[2]["native_spots"]["excess"]["xy"][0] = 0
        self.assertEqual(result["frames"][2]["native_spots"]["excess"]["xy"], [24, 8])

    def test_truncated_stream_does_not_finalize_an_incomplete_window(self):
        seen = []
        pairs = [(self.image, self.image)] * 3
        with self.assertRaisesRegex(ValueError, "Expected 4 frames"):
            compare_frame_pairs(pairs, 4, 30, 48, 32, 18, on_measurement=seen.append)
        self.assertEqual([r["frame"] for r in seen], [0, 1])

    def test_detail_lost_on_a_moving_surface(self):
        rng = np.random.default_rng(59)
        patch = rng.integers(30, 180, size=(120, 240, 1), dtype=np.uint8).repeat(3, axis=2)
        images = [np.roll(patch, i, axis=1) for i in range(3)]
        candidate = [images[0], images[1], cv2.GaussianBlur(images[2], (0, 0), 1.5)]
        self.write(images, candidate)
        before = compare(self.a, self.b, 3, 30, 240, 120, 18)
        after = compare(self.a, self.b, 3, 30, 240, 120, 18, detail_frames=[0, 2])
        first = after["frames"][0].pop("detail")
        moving = after["frames"][2].pop("detail")
        self.assertEqual(first["reference_tiles"], 2)
        self.assertEqual(first["relative_contrast"], 1.0)
        self.assertLess(moving["relative_contrast"], 0.4)
        self.assertLess(moving["absolute_contrast"], moving["relative_contrast"])
        self.assertEqual(before, after)

    def test_detail_distinguishes_gain_from_sharpness(self):
        scene = self.image.copy()
        scene[:, ::4] = 45
        self.write([scene] * 3, [scene * 2] * 3)
        test = compare(self.a, self.b, 3, 30, 48, 32, 18, detail_frames=[1])
        detail = test["frames"][1]["detail"]
        self.assertAlmostEqual(detail["relative_contrast"], 1.0, places=4)
        self.assertAlmostEqual(detail["absolute_contrast"], 2.0, places=4)

    def test_detail_includes_flattened_tiles_and_handles_empty_reference(self):
        striped = self.image.copy()
        striped[::2] = 200
        self.write([self.image, striped, striped], [striped, self.image, self.image])
        report = compare(self.a, self.b, 3, 30, 48, 32, 18, detail_frames=[0, 1])
        json.dumps(report, allow_nan=False)
        flat = report["frames"][0]["detail"]
        self.assertEqual(flat["reference_tiles"], 0)
        self.assertIsNone(flat["relative_contrast"])
        self.assertIsNone(flat["absolute_contrast"])
        lost = report["frames"][1]["detail"]
        self.assertEqual(lost["reference_tiles"], 1)
        self.assertEqual(lost["relative_contrast"], 0.0)
        self.assertEqual(lost["absolute_contrast"], 0.0)

    def test_detail_requires_valid_frame_indices(self):
        self.write([self.image] * 3, [self.image] * 3)
        for invalid in [[-1], [3], [0, 3], [0.5], [True]]:
            with self.assertRaisesRegex(ValueError, "Detail"):
                compare(self.a, self.b, 3, 30, 48, 32, 18, detail_frames=invalid)

    def test_exact_with_real_changes(self):
        seq = [self.image, self.image + 100, self.image, self.image]
        self.write(seq, seq)
        result = self.run_pair(4)
        self.assertEqual(result["mae"], 0)
        self.assertIsNone(result["psnr_db"])
        self.assertTrue(result["decoded_rgb_equal"])
        self.assertEqual(result["unequal_pixel_fraction"], 0)
        self.assertEqual(result["flash_candidates"], [])
        self.assertEqual(result["repeat_candidates"], [])
        self.assertEqual(result["frames"][1]["reference_flash"]["blocks"], 24)

    def test_flash_and_bias(self):
        altered = self.image.copy()
        altered[16:24, 8:16] += 60
        self.write([self.image] * 3, [self.image, altered, self.image])
        result = self.run_pair()
        self.assertEqual(result["flash_candidates"], [1])
        self.assertEqual(result["frames"][1]["unmatched_flash"]["blocks"], 1)
        self.assertEqual(result["frames"][1]["unmatched_flash"]["xy"], [12, 20])
        self.assertEqual(result["frames"][1]["unequal_pixels"], 64)
        self.assertAlmostEqual(result["mae"], 60 / 72)
        self.assertAlmostEqual(result["psnr_db"], 10 * np.log10(255**2 / (60**2 / 72)))

    def test_color_direction(self):
        shifted = self.image.copy()
        shifted[:, :, 2] -= 50
        shifted[:, :, 0] += 10
        self.write([self.image] * 3, [shifted] * 3)
        result = self.run_pair()
        self.assertEqual(result["frames"][1]["bias_rgb"], [-50, 0, 10])
        self.assertEqual(result["mae"], 20)
        self.assertEqual(result["flash_candidates"], [])

    def test_frozen_frame_and_step(self):
        self.write([self.image, self.image + 30, self.image + 40], [self.image, self.image, self.image + 40])
        result = self.run_pair()
        self.assertEqual(result["repeat_candidates"], [1])
        self.assertEqual(result["flash_candidates"], [])
        self.assertEqual(result["frames"][1]["change_error"]["blocks"], 24)

    def test_persistent_brightness_step(self):
        image = np.full((256, 256, 3), 75, np.uint8)
        # A step at the second frame does not return to its former value on the third.
        self.write([image] * 3, [image, image + 60, image + 60])
        report = compare(self.a, self.b, 3, 30, 256, 256, 18, track_steps=True)
        self.assertEqual(report["flash_candidates"], [])
        self.assertEqual(report["step_candidates"], [1])
        step = report["frames"][1]["tracked_step"]
        self.assertGreater(step["excess"]["blocks"], 0)
        self.assertAlmostEqual(step["excess"]["peak"], 60, places=3)
        self.assertGreater(step["candidate"]["valid_fraction"], 0.5)
        json.dumps(report, allow_nan=False)

    def test_matching_motion_with_exposure_offset(self):
        # The same moving texture and common lighting change should cancel.
        rng = np.random.default_rng(42)
        image = rng.integers(30, 175, (256, 256, 3), dtype=np.uint8)
        sequence = [image, np.roll(image, 8, axis=1) + 32, np.roll(image, 16, axis=1) + 32]
        self.write(sequence, [x + 12 for x in sequence])
        report = compare(self.a, self.b, 3, 30, 256, 256, 18, track_steps=True)
        self.assertEqual(report["step_candidates"], [])
        self.assertEqual(report["mae"], 12)

    def test_opposite_direction_steps_do_not_cancel(self):
        image = np.full((256, 256, 3), 100, np.uint8)
        self.write([image, image + 40, image + 40], [image, image - 40, image - 40])
        report = compare(self.a, self.b, 3, 30, 256, 256, 18, track_steps=True)
        self.assertEqual(report["step_candidates"], [1])
        self.assertAlmostEqual(report["frames"][1]["tracked_step"]["excess"]["peak"], 40, places=3)

    def test_too_small_for_motion_tracking(self):
        self.write([self.image] * 3, [self.image] * 3)
        with self.assertRaisesRegex(ValueError, "16 luminance blocks"):
            compare(self.a, self.b, 3, 30, 48, 32, 18, track_steps=True)

    def test_repeated_flicker_tracks_weakest_change_and_cancels_reference(self):
        image = np.full((128, 192, 3), 75, np.uint8)
        sequence = [image + offset for offset in (0, 35, 5, 45, 0, 50)]
        self.write([image] * len(sequence), sequence)
        report = compare(self.a, self.b, 6, 30, 192, 128, 18, flicker_threshold=10)
        events = report["flicker_candidates"]
        self.assertEqual([(e["start"], e["end"]) for e in events], [(0, 4), (0, 5)])
        self.assertAlmostEqual(events[0]["peak"], 30, places=3)
        self.assertGreater(events[0]["blocks"], 0)
        json.dumps(report, allow_nan=False)
        self.write(sequence, [x + 20 for x in sequence])
        report = compare(self.a, self.b, 6, 30, 192, 128, 18, flicker_threshold=10)
        self.assertEqual(report["flicker_candidates"], [])

    def test_flicker_follows_a_moving_surface(self):
        flicker = FlickerHistory(10)
        change = np.zeros((16, 20), np.float32)
        flow = np.zeros((16, 20, 2), np.float32)
        flow[:, :, 0] = -1
        for i in range(1, 5):
            change.fill(0)
            change[8, 6 + i] = 10 * (-1) ** i
            event = flicker.update(i, change, flow)
            if i < 4:
                self.assertIsNone(event)
        self.assertEqual(event, {"start": 0, "end": 4, "blocks": 1, "peak": 10.0, "xy": [84, 68]})

    def test_flicker_stops_on_lost_track_or_interrupted_pattern(self):
        for reason in ("lost", "weak", "monotone", "edge"):
            flicker = FlickerHistory(10)
            for i in range(1, 6):
                change = np.full((16, 20), 30 * (-1) ** i, np.float32)
                flow = np.zeros((16, 20, 2), np.float32)
                if i == 3:
                    if reason == "lost":
                        flow.fill(np.nan)
                    elif reason == "edge":
                        flow[:, :, 0] = 20
                    elif reason == "weak":
                        change.fill(-9)
                    else:
                        change.fill(30)
                self.assertIsNone(flicker.update(i, change, flow), reason)

    def test_flicker_needs_a_valid_threshold_and_five_frames(self):
        for count, value in [(5, 0), (5, True), (5, 256), (5, float("nan")), (4, 10)]:
            with self.assertRaisesRegex(ValueError, "Flicker threshold"):
                compare(self.a, self.b, count, 30, 192, 128, 18, flicker_threshold=value)
            with self.assertRaisesRegex(ValueError, "Flicker threshold"):
                compare(self.a, self.b, count, 30, 192, 128, 18, channel_flicker_threshold=value)

    def test_channel_flicker_can_have_little_change_in_luma(self):
        image = np.full((128, 192, 3), 85, np.uint8)
        red = image.copy()
        red[:, :, 2] += 32
        self.write([image] * 5, [image, red, image, red, image])
        report = compare(self.a, self.b, 5, 30, 192, 128, 18, flicker_threshold=10, channel_flicker_threshold=12)
        self.assertEqual(report["flicker_candidates"], [])
        self.assertEqual(len(report["channel_flicker_candidates"]), 1)
        event = report["channel_flicker_candidates"][0]
        self.assertEqual((event["start"], event["end"], event["channel"]), (0, 4, "R"))
        self.assertAlmostEqual(event["peak"], 32, places=3)
        json.dumps(report, allow_nan=False)

    def test_channel_flicker_requires_same_channel_in_reference(self):
        image = np.full((128, 192, 3), 80, np.uint8)
        blue, red = image.copy(), image.copy()
        blue[:, :, 0] += 35
        red[:, :, 2] += 35
        seq = [image, blue, image, blue, image]
        self.write([image, red, image, red, image], seq)
        report = compare(self.a, self.b, 5, 30, 192, 128, 18, channel_flicker_threshold=12)
        self.assertEqual([e["channel"] for e in report["channel_flicker_candidates"]], ["B"])
        self.assertNotIn("flicker_candidates", report)
        self.write(seq, [x + 25 for x in seq])
        report = compare(self.a, self.b, 5, 30, 192, 128, 18, channel_flicker_threshold=12)
        self.assertEqual(report["channel_flicker_candidates"], [])

    def test_missing_frame(self):
        self.write([self.image] * 3, [self.image] * 3)
        (self.b / "b-2.png").unlink()
        with self.assertRaisesRegex(ValueError, "Missing or duplicate"):
            self.run_pair()

    def test_count_mismatch(self):
        self.write([self.image] * 3, [self.image] * 3)
        with self.assertRaisesRegex(ValueError, "Expected 4"):
            self.run_pair(4)
        (self.b / "b-3.png").unlink()
        with self.assertRaises(ValueError):
            self.run_pair()

    def test_wrong_size(self):
        self.write([self.image] * 3, [self.image[:30]] * 3)
        with self.assertRaisesRegex(ValueError, "needs 48x32"):
            self.run_pair()

    def test_alpha(self):
        with_alpha = cv2.cvtColor(self.image, cv2.COLOR_BGR2BGRA)
        with_alpha[0, 0, 3] = 7
        self.write([self.image] * 3, [with_alpha] * 3)
        with self.assertRaisesRegex(ValueError, "Transparent"):
            self.run_pair()

    def test_same_input_or_invalid_settings(self):
        with self.assertRaisesRegex(ValueError, "distinct"):
            compare(self.a, self.a, 3, 30, 48, 32, 18)
        for args in [(2, 30, 48, 32, 18), (3, 0, 48, 32, 18), (3, 30, 47, 32, 18), (3, 30, 48, 32, 0)]:
            with self.assertRaises(ValueError):
                compare(self.a, self.b, *args)

    def test_short_dark_flash_against_moving_reference(self):
        ref = [self.image + 20, self.image + 30, self.image + 40]
        test = [im.copy() for im in ref]
        test[1][8:16, 8:16] -= 40
        self.write(ref, test)
        result = self.run_pair()
        self.assertEqual(result["flash_candidates"], [1])
        self.assertEqual(result["frames"][1]["reference_flash"]["blocks"], 0)
        self.assertEqual(result["frames"][1]["unmatched_flash"]["blocks"], 1)
        self.assertFalse(result["decoded_rgb_equal"])

    def test_native_spot_at_edge_and_in_blue_channel(self):
        test = [self.image.copy() for _ in range(5)]
        test[1][0, 0] = 0
        test[3][-1, -1, 0] += 130
        self.write([self.image] * 5, test)
        without = self.run_pair(5)
        self.assertNotIn("spot_candidates", without)
        result = compare(self.a, self.b, 5, 30, 48, 32, 18, spot_threshold=75)
        self.assertEqual(result["mae"], without["mae"])
        self.assertEqual(result["flash_candidates"], [])
        self.assertEqual(result["spot_candidates"], [1, 3])
        self.assertNotIn("native_spots", result["frames"][0])
        self.assertNotIn("native_spots", result["frames"][-1])
        dark = result["frames"][1]["native_spots"]["excess"]
        self.assertEqual((dark["pixels"], dark["peak"], dark["xy"], dark["direction"]), (1, 75, [0, 0], "down"))
        blue = result["frames"][3]["native_spots"]["excess"]
        self.assertEqual(blue, {"pixels": 1, "peak": 130, "xy": [47, 31], "channel": "B", "direction": "up"})
        json.dumps(result, allow_nan=False)

    def test_native_spot_accounts_for_motion_and_reference(self):
        ref = [self.image.copy() for _ in range(3)]
        test = [self.image.copy() for _ in range(3)]
        for i in range(3):
            test[i][6, 6 + 5 * i] = 255
        ref[1][18, 19, 2] += 110
        test[1][18, 20, 2] += 130
        self.write(ref, test)
        result = compare(self.a, self.b, 3, 30, 48, 32, 18, spot_threshold=21)
        self.assertEqual(result["spot_candidates"], [])
        spots = result["frames"][1]["native_spots"]
        self.assertEqual(spots["candidate"]["pixels"], 1)
        self.assertEqual(spots["reference"]["peak"], 110)
        self.assertEqual(spots["excess"]["peak"], 20)
        self.assertEqual(spots["excess"]["channel"], "R")

    def test_native_spot_preserves_sign_and_channel(self):
        ref, test = self.image.copy(), self.image.copy()
        ref[9, 17, 1] = 0
        ref[26, 6, 0] = 255
        test[9, 17, 1] = 150
        test[26, 6, 2] = 255
        self.write([self.image, ref, self.image], [self.image, test, self.image])
        result = compare(self.a, self.b, 3, 30, 48, 32, 18, spot_threshold=75)
        self.assertEqual(result["frames"][1]["native_spots"]["excess"]["pixels"], 2)

    def test_motion_attribution_preserves_fast_foreground_flags(self):
        rng = np.random.default_rng(7)
        patch = rng.integers(30, 100, (128, 160, 3), dtype=np.uint8)
        patch[50:68, 64:82] = rng.integers(220, 256, (18, 18, 3), dtype=np.uint8)
        test = [
            cv2.warpAffine(
                patch,
                np.array([[1, 0, dx], [0, 1, 0]], dtype=np.float32),
                (160, 128),
                borderMode=cv2.BORDER_REPLICATE,
            )
            for dx in (-20, 0, 20)
        ]
        self.write([patch] * 3, test)
        original = compare(self.a, self.b, 3, 30, 160, 128, 18, spot_threshold=96)
        tracked = compare(self.a, self.b, 3, 30, 160, 128, 18, spot_threshold=96, track_spots=True)
        spot = tracked["frames"][1]["native_spots"]
        motion = spot.pop("motion")
        self.assertEqual(original, tracked)
        self.assertGreater(spot["excess"]["pixels"], 100)
        self.assertEqual(motion["matched"] + motion["unresolved"], spot["excess"]["pixels"])
        self.assertGreater(motion["matched"], 0.9 * spot["excess"]["pixels"])
        self.assertAlmostEqual(motion["median_travel_px"], 20.0, delta=0.25)

    def test_motion_attribution_keeps_isolated_flashes_and_edges_unresolved(self):
        ref = self.image
        bright = ref.copy()
        bright[0, 0, 2] = 255
        bright[16, 24] = 255
        result = compare_frame_pairs(
            ((ref, image) for image in (ref, bright, ref)), 3, 30, 48, 32, 18, region_threshold=96, track_spots=True
        )
        spots = result["frames"][1]["native_spots"]
        self.assertEqual(spots["motion"], {"matched": 0, "unresolved": 2, "median_travel_px": None})
        self.assertIn("largest_region", spots)
        json.dumps(result, allow_nan=False)

    def test_motion_attribution_no_excess_or_missing_threshold(self):
        pairs = [(self.image, self.image)] * 3
        with self.assertRaisesRegex(ValueError, "spot or region threshold"):
            compare_frame_pairs(pairs, 3, 30, 48, 32, 18, track_spots=True)
        result = compare_frame_pairs(pairs, 3, 30, 48, 32, 18, spot_threshold=96, track_spots=True)
        motion = result["frames"][1]["native_spots"]["motion"]
        self.assertEqual(motion, {"matched": 0, "unresolved": 0, "median_travel_px": None})

    def test_motion_attribution_preserves_a_full_screen_flash_across_batches(self):
        dark = np.zeros((256, 256, 3), dtype=np.uint8)
        bright = np.full_like(dark, 255)
        result = compare_frame_pairs(
            ((dark, frame) for frame in (dark, bright, dark)), 3, 30, 256, 256, 18, spot_threshold=96, track_spots=True
        )
        spots = result["frames"][1]["native_spots"]
        self.assertEqual(spots["excess"]["pixels"], 256 * 256)
        self.assertEqual(spots["motion"], {"matched": 0, "unresolved": 256 * 256, "median_travel_px": None})

    def test_connected_excursions_rank_a_hole_above_isolated_pixels(self):
        test = [self.image.copy() for _ in range(5)]
        test[1][::3, ::3, 0] = 220
        test[3][:4, 43:, 0] = 112
        test[3][4, 42, 2] = 38  # A diagonal neighbor, another sign and channel.
        test[3][-1, 0] = 255
        self.write([self.image] * 5, test)
        original = compare(self.a, self.b, 5, 30, 48, 32, 18, spot_threshold=96)
        result = compare(self.a, self.b, 5, 30, 48, 32, 18, spot_threshold=96, region_threshold=37)
        self.assertNotIn("region_candidates", original)
        self.assertEqual(original["spot_candidates"], [1, 3])
        self.assertEqual(result["spot_candidates"], original["spot_candidates"])
        self.assertEqual(result["mae"], original["mae"])
        self.assertEqual(result["region_candidates"], [3, 1])
        self.assertEqual(result["frames"][1]["native_spots"]["largest_region"]["pixels"], 1)
        area = result["frames"][3]["native_spots"]["largest_region"]
        self.assertEqual(area, {"pixels": 21, "xywh": [42, 0, 6, 5]})
        self.assertIsNone(result["frames"][2]["native_spots"]["largest_region"])
        json.dumps(result, allow_nan=False)

    def test_region_uses_unmatched_motion_and_handles_a_full_frame(self):
        brighter = self.image + 32
        self.write([self.image, brighter, self.image], [self.image, brighter, self.image])
        result = compare(self.a, self.b, 3, 30, 48, 32, 18, region_threshold=32)
        self.assertEqual(result["region_candidates"], [])
        self.write([self.image] * 3, [self.image, brighter, self.image])
        result = compare(self.a, self.b, 3, 30, 48, 32, 18, region_threshold=32)
        self.assertEqual(result["region_threshold"], 32)
        self.assertEqual(result["region_candidates"], [1])
        area = result["frames"][1]["native_spots"]["largest_region"]
        self.assertEqual(area, {"pixels": 48 * 32, "xywh": [0, 0, 48, 32]})
        for value in (0, 256, True, 1.5):
            with self.assertRaises(ValueError):
                compare(self.a, self.b, 3, 30, 48, 32, 18, region_threshold=value)

    def test_invalid_spot_threshold(self):
        for threshold in (0, 256, 1.5, True):
            with self.assertRaisesRegex(ValueError, "spot threshold"):
                compare(self.a, self.b, 3, 30, 48, 32, 18, spot_threshold=threshold)

    def test_twelve_frame_leak(self):
        image = np.full((128, 192, 3), 55, np.uint8)
        test = [image] + [image + 35] * 12 + [image]
        self.write([image] * len(test), test)
        result = compare(self.a, self.b, len(test), 30, 192, 128, 18, track_steps=True)
        self.assertEqual(result["flash_candidates"], [])
        self.assertEqual(len(result["return_candidates"]), 1)
        event = result["return_candidates"][0]
        self.assertEqual((event["start"], event["end"], event["first_change"]), (1, 13, "brighter"))
        self.assertGreater(event["blocks"], 50)
        json.dumps(result, allow_nan=False)
        self.write(test, test)
        same = compare(self.a, self.b, len(test), 30, 192, 128, 18, track_steps=True)
        self.assertEqual(same["return_candidates"], [])

    def test_return_follows_surface_and_rejects_lost_tracks(self):
        flow = np.zeros((8, 24, 2), np.float32)
        flow[:, :, 0] = -2
        initial = np.zeros(flow.shape[:2], np.float32)
        initial[3, 5] = -50
        for lost in (False, True):
            steps = StepHistory(18)
            self.assertEqual(steps.update(1, initial, flow), [])
            middle = flow.copy()
            if lost:
                middle[3, 7] = np.nan
            self.assertEqual(steps.update(2, np.zeros_like(initial), middle), [])
            last = np.zeros_like(initial)
            last[3, 9] = 30
            last[3, 5] = 65  # Same pixel, different surface.
            events = steps.update(3, last, flow)
            if lost:
                self.assertEqual(events, [])
            else:
                self.assertEqual(len(events), 1)
                self.assertEqual(events[0]["blocks"], 1)
                self.assertEqual(events[0]["start_xy"], [44, 28])
                self.assertEqual(events[0]["xy"], [76, 28])
                self.assertEqual(events[0]["first_change"], "darker")

    def test_return_needs_opposite_change_within_history(self):
        flow = np.zeros((8, 8, 2), np.float32)
        first = np.full((8, 8), 42.0, np.float32)
        still = np.zeros_like(first)
        for duration in (1, 2, 30, 31):
            history = StepHistory(18)
            history.update(1, first, flow)
            for i in range(2, duration + 1):
                history.update(i, still, flow)
            events = history.update(duration + 1, -first, flow)
            self.assertEqual(len(events), int(duration in (2, 30)))
        history = StepHistory(18)
        history.update(1, first, flow)
        history.update(2, still, flow)
        self.assertEqual(history.update(3, first, flow), [])

    def test_ffmpeg_video(self):
        paths = [self.root / "ref.mkv", self.root / "test.mkv"]
        for path in paths:
            writer = cv2.VideoWriter(str(path), cv2.CAP_FFMPEG, cv2.VideoWriter_fourcc(*"FFV1"), 30, (48, 32))
            self.assertTrue(writer.isOpened())
            try:
                for i in range(6):
                    writer.write(self.image + (50 if path == paths[1] and i == 3 else 0))
            finally:
                writer.release()
        result = compare(*paths, 6, 30, 48, 32, 18)
        self.assertEqual(result["flash_candidates"], [3])
        self.assertAlmostEqual(result["mae"], 50 / 6)
        with self.assertRaisesRegex(ValueError, "Frame rate mismatch"):
            compare(*paths, 6, 24, 48, 32, 18)


if __name__ == "__main__":
    unittest.main()
