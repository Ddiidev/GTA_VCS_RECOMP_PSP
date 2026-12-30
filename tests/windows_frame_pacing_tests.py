#!/usr/bin/env python3
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from report_windows_frame_pacing import game_clock_summary, guest_clock_summary, report, thread_cpu_summary


class ThreadCpuTests(unittest.TestCase):
    def test_use_matching_intervals_and_include_zero_ticks(self):
        frames = {0: dict(frame_us=500_000, vblank_thread_cpu_us=750_000),
                  1: dict(frame_us=500_000, vblank_thread_cpu_us=0),
                  2: dict(frame_us=1_000_000),
                  3: dict(frame_us=0, vblank_thread_cpu_us=1_000_000)}
        summary = thread_cpu_summary(frames)
        self.assertEqual(summary['samples'], 2)
        self.assertEqual(summary['mean_cpu_ms_per_vblank'], 375)
        self.assertEqual(summary['busy_percent_of_one_thread'], 75)

    def test_no_percentage_for_missing_or_subsecond_samples(self):
        self.assertIsNone(thread_cpu_summary({1: dict(frame_us=16_666)}))
        sample = thread_cpu_summary({1: dict(frame_us=16_666, vblank_thread_cpu_us=31_250)})
        self.assertIsNone(sample['busy_percent_of_one_thread'])


class GuestClockTests(unittest.TestCase):
    def test_regular_presentations_can_hide_speedup(self):
        rows = {i: dict(frame_us=16684, guest_us=25026 if 180 <= i < 360 else 16684)
                for i in range(540)}
        result = guest_clock_summary(rows)
        self.assertAlmostEqual(result['speed_ratio'], 7 / 6)
        self.assertAlmostEqual(result['drift_seconds'], 1.50156)
        peak = result['fastest_three_seconds']
        self.assertEqual((peak['first_vblank'], peak['last_vblank']), (180, 359))
        self.assertAlmostEqual(peak['speed_ratio'], 1.5)

    def test_count_elapsed_time_across_changes_in_cadence(self):
        rows = {i: dict(frame_us=dt, guest_us=dt)
                for i, dt in enumerate([33333] * 60 + [8342] * 120)}
        result = guest_clock_summary(rows)
        self.assertEqual(result['speed_ratio'], 1)
        self.assertEqual(result['fastest_three_seconds']['last_vblank'], 179)

    def test_missing_samples_break_continuity_but_zero_guest_is_valid(self):
        row = dict(frame_us=1_000_000, guest_us=1_000_000)
        for gap in ({}, {3: dict(frame_us=1_000_000)}, {3: dict(frame_us=0, guest_us=1000)}):
            result = guest_clock_summary({1: row, 2: row, **gap, 4: row, 5: dict(frame_us=1_000_000, guest_us=0)})
            self.assertEqual(result['samples'], 4)
            self.assertEqual(result['drift_seconds'], -1)
            self.assertIsNone(result['fastest_three_seconds'])
        self.assertIsNone(guest_clock_summary({1: dict(frame_us=2000)}))

    def test_game_clock_is_independent_of_shared_120_hz_vblanks(self):
        frames = {i: dict(frame_us=8333 if i % 3 else 8334, pal_game_ms=(i // 2) * 1000 // 60)
                  for i in range(361)}
        result = game_clock_summary(frames)
        self.assertEqual(result['samples'], 360)
        self.assertEqual(result['game_seconds'], 3)
        self.assertEqual(result['fastest_three_seconds']['speed_ratio'], 1)
        for row in frames.values():
            row['pal_game_ms'] *= 2
        self.assertEqual(game_clock_summary(frames)['speed_ratio'], 2)

    def test_no_clock_delta_across_menu_invalid_sample_gap_or_reset(self):
        frames = {i: dict(frame_us=16000, pal_game_ms=ms)
                  for i, ms in enumerate((100, 116, 132, 148, None, 170, 0, 16, 32))}
        frames[2].update(frame_us=5000000, guest_us=16000)
        del frames[7]
        result = game_clock_summary(frames)
        self.assertEqual(result['samples'], 2)
        self.assertEqual(result['speed_ratio'], 1)
        self.assertIsNone(result['fastest_three_seconds'])
        self.assertIsNone(game_clock_summary({1: dict(frame_us=16000, guest_us=16000)}))

    def test_mixed_capture_keeps_clocks_but_excludes_fps(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'stderr.log'
            path.write_text(''.join(
                f'[frame-time] vblank={i} timestamp_us={16000*i} frame_us=16000 '
                f'guest_us=16000 pal_game_ms={16*i} native_render={int(i != 4)}\n'
                f'[frame-cadence] event=game timestamp_us={16000*i-1} source=guest\n'
                for i in range(1, 6)))
            mixed = report(path, None, None, None, None)
            self.assertEqual(mixed['fps_excluded']['first_vblank'], 4)
            for key in ('native_frame_cadence_by_source', 'presented_frame_cadence_by_source',
                        'host_vblank_cadence'):
                self.assertIsNone(mixed[key])
            self.assertEqual(mixed['game_clock']['speed_ratio'], 1)
            native = report(path, 1, 3, None, None)
            self.assertIsNone(native['fps_excluded'])
            self.assertIn('guest', native['native_frame_cadence_by_source'])


if __name__ == '__main__':
    unittest.main()
