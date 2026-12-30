"""The Deck A/B harness must reject incomplete samples and report the submission side honestly."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('deck_pool_ab', ROOT / 'tools/deck_pool_ab.py')
harness = importlib.util.module_from_spec(spec)
spec.loader.exec_module(harness)


def write_case(case, first, last, drop=(), frame_ms=lambda number: 16.0 + number % 3, t_s=None):
    """A completed case with a synthetic frame TSV: frames (first, last) except those dropped."""
    rows = []
    for number in range(first, last + 1):
        if number in drop:
            continue
        interval = frame_ms(number)
        for key, value in [('@frame_ms', interval), ('@nvn_ms', interval / 2), ('@sub_wall_ms', interval / 2),
                           ('@sub_cpu_ms', interval / 4), ('@queue_lock_ms', 0.0), ('@queue_api_ms', 0.2),
                           ('@work_ms', interval), ('@proc_cpu_ms', 50.0), ('@present_effective_ticks', 1.0),
                           ('@present_guest_ticks', 2.0)]:
            rows.append(f'{number}\t{key}\t{value}')
        if t_s is not None:
            rows.append(f'{number}\t@t_s\t{t_s(number):.3f}')
    (case / 'frame-timing.tsv').write_text('\n'.join(rows) + '\n')
    (case / 'session.json').write_text(json.dumps(dict(source_commit='a' * 40, pool_mode='copy',
                                                      scene='opening cave')))
    (case / 'sampling-report.json').write_text(json.dumps(
        dict(samples=50, valid_foreground_sample=True, focus_restored=True,
             timing_start_frame=first, timing_end_frame=last, sample_start_time=100.0, sample_end_time=150.0,
             power_limits={'/sys/class/hwmon/hwmon6/power1_cap': '15000000'}, gamescope_rate_properties=[])))
    (case / 'result.json').write_text(json.dumps(dict(player_saves_unchanged=True, player_save_files=77)))


class HarnessTest(unittest.TestCase):
    def test_settings_fixture_has_the_permissions_required_by_the_runtime(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            source = root / 'fixture.ini'
            config = root / 'config'
            config.mkdir()
            contents = b'anchor=0\nfps=30\ngyro=1\n'
            source.write_bytes(contents)
            previous = os.umask(0o022)
            try:
                digest = harness.copy_settings_fixture(source, config)
            finally:
                os.umask(previous)
            actual = config / 'totk-native' / 'control.ini'
            self.assertEqual(stat.S_IMODE(actual.stat().st_mode), 0o600)
            self.assertEqual(actual.read_bytes(), contents)
            self.assertEqual(digest, hashlib.sha256(contents).hexdigest())

    def test_near_black_viewport_is_reported_beside_a_valid_foreground_sample(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            for file in ('03-world-before-sample.png', '04-world-after-sample.png'):
                (case / file).touch()
            with patch.object(harness.shutil, 'which', return_value='/usr/bin/ffmpeg'), patch.object(
                harness.subprocess, 'check_output', return_value=bytes(2_000) + b'\xff'
            ):
                summary = harness.summarize(case)
            self.assertEqual(summary['selected_frames'], 99)
            self.assertLess(summary['scene_viewport']['before']['nonblack_fraction'], 0.005)
            self.assertTrue(any('near-black center viewport' in note for note in summary['limits']))
            self.assertTrue(any('matches in both boundary captures' in note for note in summary['limits']))

    def test_world_window_uses_two_counters_written_after_confirmation(self):
        with tempfile.TemporaryDirectory() as name:
            log = Path(name) / 'ultratears.log'

            def write_counter(stream, present, draws):
                stream.write(f'[totk-gfx] [vk] present {present}: shaders loaded 4000, '
                             f'without translation 0; draws {draws}, skipped 0\n')

            with log.open('w') as stream:
                write_counter(stream, 300, 900000)
                write_counter(stream, 600, 3000000)
            offset = log.stat().st_size
            self.assertIsNone(harness.render_window(log, offset))
            with log.open('a') as stream:
                write_counter(stream, 900, 3039000)
            self.assertIsNone(harness.render_window(log, offset))
            with log.open('a') as stream:
                write_counter(stream, 1200, 3078000)
            self.assertEqual(harness.render_window(log, offset)['draws_per_frame'], 130)
            with log.open('a') as stream:
                write_counter(stream, 1500, 5178000)
            self.assertEqual(harness.render_window(log, offset),
                             dict(first_present=1200, last_present=1500, draws_per_frame=7000))

    def test_quiet_world_window_requires_contiguous_frames_after_confirmation(self):
        with tempfile.TemporaryDirectory() as name:
            timing = Path(name) / 'frame-timing.tsv'
            first = 1201
            last = first + harness.WORLD_DRAW_WINDOW - 1

            def row(frame, draws=7200):
                return f'{frame}\t@draws\t{draws}.000\n'

            old = ''.join(row(frame) for frame in range(first - harness.WORLD_DRAW_WINDOW, first))
            window = ''.join(row(frame) for frame in range(first, last + 1))
            timing.write_text(old)
            self.assertIsNone(harness.timing_render_window(timing, first - 1))
            timing.write_text(old + window.replace(row(first + 10), ''))
            self.assertIsNone(harness.timing_render_window(timing, first - 1))
            timing.write_text(old + window + f'{last + 1}\t@draws\t999')
            self.assertEqual(harness.timing_render_window(timing, first - 1),
                             dict(first_present=first, last_present=last, draws_per_frame=7200,
                                  source='frame_timing_tsv'))

    def test_percentiles_cover_only_the_sample_window(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            summary = harness.summarize(case)
            self.assertEqual(summary['selected_frames'], 99)                 # (first, last) exclusive
            self.assertEqual(summary['first_exclusive_frame'], 100)
            self.assertAlmostEqual(summary['game_present_fps_from_mean_interval'],
                                   1000 / (16.0 + sum(n % 3 for n in range(101, 200)) / 99), places=6)
            for key in harness.REQUIRED_METRICS:
                self.assertIn(key, summary['metrics_ms'], key)
            self.assertEqual(summary['metrics_ms']['@queue_api_ms']['p95'], 0.2)
            self.assertFalse(summary['hardware_validated'])
            self.assertIn('queue timings are host submission intervals, not GPU execution',
                          summary['limits'])
            self.assertTrue((case / 'timing-summary.json').is_file())

    def test_schedstat_rows_are_reported_as_measured_and_missing_as_na(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            rows = [line for line in (case / 'frame-timing.tsv').read_text().splitlines()]
            extra = []
            for number in range(101, 200):
                if number == 101:
                    extra.append(f'{number}\t@sched_wait_ms\t-1')
                    extra.append(f'{number}\t@sched_switches\t-1')
                elif number == 150:
                    extra.append(f'{number}\t@sched_wait_ms\t2.5')
                    extra.append(f'{number}\t@sched_switches\t3')
                else:
                    extra.append(f'{number}\t@sched_wait_ms\t1.0')
                    extra.append(f'{number}\t@sched_switches\t2')
            (case / 'frame-timing.tsv').write_text('\n'.join(rows + extra) + '\n')
            summary = harness.summarize(case)
            wait = summary['metrics_ms']['@sched_wait_ms']
            self.assertEqual(wait['frames'], 98)                      # the -1 first sample is excluded
            self.assertAlmostEqual(wait['mean'], (97 * 1.0 + 2.5) / 98, places=6)
            switches = summary['metrics_ms']['@sched_switches']
            self.assertEqual(switches['frames'], 98)
            self.assertAlmostEqual(switches['mean'], (97 * 2.0 + 3.0) / 98, places=6)
            write_case(case, 100, 200)
            summary = harness.summarize(case)
            self.assertNotIn('@sched_wait_ms', summary['metrics_ms'])

    def test_a_gpu_pass_profiled_run_is_flagged_as_a_diagnostic(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            session = json.loads((case / 'session.json').read_text())
            session['gpu_passprof_after_s'] = 40
            session['gpu_passprof_draws'] = 6000
            (case / 'session.json').write_text(json.dumps(session))
            summary = harness.summarize(case)
            self.assertEqual(summary['gpu_passprof_after_s'], 40)
            self.assertEqual(summary['gpu_passprof_draws'], 6000)
            self.assertIn('GPU pass profiling active: this run is a pass breakdown, not a frame-rate sample',
                          summary['limits'])
            self.assertIsNone(summary['gpu_pass_profile'])       # no log in this case: nothing invented

    def test_the_draws_gate_is_a_reserved_variable_and_an_arm_may_not_move_it(self):
        self.assertIn('TOTK_GPU_PASSPROF_DRAWS', harness.RESERVED_ENV)
        with self.assertRaises(SystemExit):
            harness.arm_env(['TOTK_GPU_PASSPROF_DRAWS=1'], {})

    def test_a_session_without_the_draws_gate_reports_no_gate(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            summary = harness.summarize(case)
            self.assertIsNone(summary['gpu_passprof_after_s'])
            self.assertIsNone(summary['gpu_passprof_draws'])

    def test_late_gpu_timestamps_are_attributed_to_their_frame_when_available(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 105)
            with (case / 'frame-timing.tsv').open('a') as stream:
                stream.write('100\t@gpu_ms\t900\n101\t@gpu_ms\t18\n102\t@gpu_ms\t-1\n104\t@gpu_ms\t22\n')
            summary = harness.summarize(case)
            self.assertEqual(summary['metrics_ms']['@gpu_ms']['mean'], 20)
            self.assertEqual(summary['metrics_ms']['@gpu_ms']['frames'], 2)
            self.assertIn('GPU timestamps available for 2/4 sampled frames', summary['limits'])

    def test_the_render_pass_breakdown_is_read_from_the_game_log(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            session = json.loads((case / 'session.json').read_text())
            session['gpu_passprof_after_s'] = 40
            (case / 'session.json').write_text(json.dumps(session))
            log = case / 'data/ultratears/ultratears.log'
            log.parent.mkdir(parents=True, exist_ok=True)
            log.write_text(
                '[totk-gfx] [vk] some unrelated line mentioning passes\n'
                '[totk-gfx] [vk] pass profile of presents 1180..1183: 1972 passes over 4 presents, '
                '73.32 ms in passes, 11.04 ms between them, 84.36 ms first to last '
                '(18.33 ms in passes per present)\n'
                '[totk-gfx] [vk]     3.569 ms x4  1280x720/6c/fmt25/d34/1606026991dc  3353 draws avg '
                'per present 0.89 ms  peak 3.569 ms\n'
                '[totk-gfx] [vk]     0.316 ms x8  640x360/8c/fmt25/d32/ffd00d5e6cb2  2 draws avg '
                'per present 0.08 ms  peak 0.101 ms\n')
            profile = harness.summarize(case)['gpu_pass_profile']
            self.assertEqual(profile['presents'], [1180, 1183])
            self.assertEqual(profile['profiled_presents'], 4)
            self.assertEqual((profile['passes'], profile['in_pass_ms'], profile['between_ms'], profile['span_ms'],
                              profile['in_pass_ms_per_present']), (1972, 73.32, 11.04, 84.36, 18.33))
            # One row per pass *kind*: count is how many passes of that shape the window held.
            self.assertEqual(profile['kinds'][0], dict(ms=3.569, count=4,
                                                       targets='1280x720/6c/fmt25/d34/1606026991dc',
                                                       extent='1280x720', shader='1606026991dc', draws_avg=3353,
                                                       ms_per_present=0.89, peak_ms=3.569))
            self.assertEqual(len(profile['kinds']), 2)
            self.assertEqual(profile['timing_method'], 'legacy_recording_order')
            log.write_text(log.read_text().replace('ms in passes per present)\n', 'ms in passes per present) [timestamp union]\n'))
            self.assertEqual(harness.summarize(case)['gpu_pass_profile']['timing_method'], 'timestamp_union')

    def test_a_long_frame_is_attributed_to_the_thread_busy_in_its_second(self):
        """The clock tie is the load-bearing part: the TSV counts from process start, the samples from wall clock."""
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            # Frame n starts 0.5 + n/30 s after process start, so every sample taken on second boundaries ties the
            # two clocks at 105 s: frame 150 starts at 110.5 s, mid-second inside the sample reported at 111.
            write_case(case, 100, 200, frame_ms=lambda n: 90.0 if n == 150 else 30.0, t_s=lambda n: 0.5 + n / 30)
            samples = []
            for second in range(109, 113):                     # wall clock; (second - 105.5) * 30 is the last frame
                row = dict(time=float(second), last_frame=int((second - 105.5) * 30),
                           thread_cpu_ms={'totk-translate': 900.0, 'totk-record-1': 900.0})
                if second == 111:                              # the second that holds frame 150
                    row['thread_cpu_ms']['totk-record-1'] = 1400.0
                samples.append(row)
            report = json.loads((case / 'sampling-report.json').read_text())
            report['device_samples'] = samples
            (case / 'sampling-report.json').write_text(json.dumps(report))
            summary = harness.summarize(case)
            found = summary['long_frame_attribution']
            self.assertEqual(found['long_frames'], 1)
            self.assertEqual(found['attributed'], 1)
            self.assertAlmostEqual(found['clock_offset_s'], 105.0, places=3)   # every sample agrees on this tie
            entry = found['frames'][0]
            self.assertEqual(entry['frame'], 150)
            self.assertEqual(entry['above_the_window_median'][0]['thread'], 'totk-record-1')
            self.assertGreater(entry['above_the_window_median'][0]['ms'], 400.0)
            self.assertIn('candidate thread, not a cause', ' '.join(summary['limits']))

    def test_attribution_reports_what_it_could_not_place(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200, frame_ms=lambda n: 90.0 if n == 150 else 30.0)   # no @t_s: no clock tie
            summary = harness.summarize(case)
            found = summary['long_frame_attribution']
            self.assertEqual(found['long_frames'], 1)           # the long frame is still reported
            self.assertEqual(found['attributed'], 0)            # only the clock tie is missing
            self.assertIn('per-second samples', found['note'])
            self.assertNotIn('long-frame thread attribution', ' '.join(summary['limits']))

    def test_write_watch_scans_are_booked_per_code_location(self):
        """The scan rows say who asked the kernel; without them the report must say "not measured"."""
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            self.assertIsNone(harness.summarize(case)['write_watch_scan'])   # a build without the attribution
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            rows = (case / 'frame-timing.tsv').read_text().rstrip('\n').split('\n')
            for n in range(101, 200):
                rows += [f'{n}\t@scan_tex_stale\t1.2', f'{n}\t@scan_tex_stale_calls\t400',
                         f'{n}\t@scan_gpu_write\t0.4', f'{n}\t@scan_gpu_write_calls\t10']
            (case / 'frame-timing.tsv').write_text('\n'.join(rows) + '\n')
            scan = harness.summarize(case)['write_watch_scan']
            self.assertEqual(scan['tex_stale']['calls_per_frame'], 400)
            self.assertEqual(scan['tex_stale']['ms_per_frame'], 1.2)
            self.assertEqual(scan['tex_stale']['frames_with_calls'], 99)
            self.assertEqual(scan['tex_stale']['frames_over_1ms'], 99)
            self.assertAlmostEqual(scan['total']['ms_per_frame'], 1.6, places=3)
            self.assertGreater(scan['total']['share_of_frame_ms'], 8.0)   # 1.6 ms of a ~17 ms frame

    def test_window_sizes_offered_are_the_panel_shape_only(self):
        """The window is a measured variable, so a wrong size has to fail before the game starts, not skew the sample."""
        self.assertEqual(harness.parse_size('1280x800'), (1280, 800))
        self.assertEqual(harness.parse_size(' 960x600 '), (960, 600))
        for bad in ('1280x720',      # the panel's width at a different height: a different amount of world
                    '960x540',       # 16:9 on a 16:10 panel
                    '600x400',       # right shape, below the smallest size offered
                    '1440x900',      # larger than the panel
                    'big'):
            with self.assertRaises(SystemExit, msg=bad):
                harness.parse_size(bad)

    def test_a_reduced_window_size_is_stated_as_the_upscale_path(self):
        """A frame time measured at 640x400 is not comparable with one at the panel size, and it is not a smaller
        scene either (the scene keeps its fixed size), so the summary has to say which one it was."""
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            panel = harness.summarize(case)
            self.assertEqual(panel['window_size'], [1280, 800])
            self.assertNotIn('below the panel', ' '.join(panel['limits']))

            session = json.loads((case / 'session.json').read_text())
            session['window_size'] = [640, 400]
            (case / 'session.json').write_text(json.dumps(session))
            reduced = harness.summarize(case)
            self.assertEqual(reduced['window_size'], [640, 400])
            stated = ' '.join(reduced['limits'])
            self.assertIn('presenting window 640x400', stated)
            self.assertIn('the scene keeps its fixed size', stated)

    def test_an_arm_may_only_move_one_switch_of_its_own(self):
        """An --env arm that would move the harness's own baseline fails before the game starts."""
        baseline = {'TOTK_POOL_COPY': '1', 'XDG_DATA_HOME': '/case/data', 'DM_NVN_TSV': '/case/f.tsv'}
        self.assertEqual(harness.arm_env(['TOTK_VK_NO_LOCAL_BARRIER=1'], baseline),
                         {'TOTK_VK_NO_LOCAL_BARRIER': '1'})
        self.assertEqual(harness.arm_env([], baseline), {})
        for bad in ('TOTK_POOL_COPY=1',     # the arm's pool mode, already set by the harness
                    'TOTK_POOL_IMPORT=1',   # the runtime prefers import: this flips a copy arm
                    'TOTK_POOL_MEM=device', # a second variable of the same arm
                    'DM_NVN_TSV=/tmp/x',    # the measurement output itself
                    'LD_PRELOAD=/tmp/x.so'):
            with self.assertRaises(SystemExit, msg=bad):
                harness.arm_env([bad], baseline)
        for bad in ('BARRIER', '1BAD=1', 'A-B=1', '=1'):
            with self.assertRaises(SystemExit, msg=bad):
                harness.arm_env([bad], baseline)

    def test_the_write_watch_is_an_arm_of_its_own_and_an_env_arm_may_not_move_it(self):
        """The copy arm's write watch is a named option, not an --env variable."""
        self.assertIn('TOTK_WRITE_WATCH', harness.RESERVED_ENV)
        with self.assertRaises(SystemExit):
            harness.arm_env(['TOTK_WRITE_WATCH=0'], {'TOTK_POOL_COPY': '1'})
        parser = argparse.ArgumentParser()
        sub = parser.add_subparsers(dest='command', required=True)
        run = sub.add_parser('run')
        run.add_argument('--dir', required=True)
        run.add_argument('--write-watch', default='on', choices=('on', 'off'))
        self.assertEqual(run.parse_args(['--dir', '/case']).write_watch, 'on')
        self.assertEqual(run.parse_args(['--dir', '/case', '--write-watch', 'off']).write_watch, 'off')

    def test_last_frame_reads_the_end_of_a_growing_tsv(self):
        with tempfile.TemporaryDirectory() as name:
            path = Path(name) / 'frame-timing.tsv'
            path.write_text(''.join(f'{n}\t@frame_ms\t30.0\n' for n in range(1, 5001)))
            self.assertEqual(harness.last_frame(path), 5000)
            path.write_text('# kind: header only\n')
            self.assertEqual(harness.last_frame(path), 0)

    def test_a_frame_missing_mid_sample_is_rejected(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200, drop={150})
            with self.assertRaises(AssertionError):
                harness.summarize(case)

    def test_an_unverified_foreground_sample_is_rejected(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            report = json.loads((case / 'sampling-report.json').read_text())
            report['valid_foreground_sample'] = False
            (case / 'sampling-report.json').write_text(json.dumps(report))
            with self.assertRaises(AssertionError):
                harness.summarize(case)

    def test_a_changed_player_save_is_rejected(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 200)
            result = json.loads((case / 'result.json').read_text())
            result['player_saves_unchanged'] = False
            (case / 'result.json').write_text(json.dumps(result))
            with self.assertRaises(AssertionError):
                harness.summarize(case)

    def test_a_duplicate_metric_row_for_one_frame_is_rejected(self):
        with tempfile.TemporaryDirectory() as name:
            case = Path(name)
            write_case(case, 100, 130)
            tsv = case / 'frame-timing.tsv'
            tsv.write_text(tsv.read_text() + '110\t@frame_ms\t99.0\n')
            with self.assertRaises(AssertionError):
                harness.summarize(case)

    def test_inventory_reads_content_and_refuses_a_symlink(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            (root / 'a.bin').write_bytes(b'one')
            self.assertEqual(set(harness.inventory(root)), {str(root / 'a.bin')})
            self.assertEqual(harness.rel_inventory(root)['a.bin']['size'], 3)
            try:
                (root / 'link').symlink_to(root / 'a.bin')
            except OSError:                          # a filesystem without symlink support
                return
            with self.assertRaises(AssertionError):
                harness.inventory(root)


class SceneDrivingTest(unittest.TestCase):
    """A scene that pans the camera must drive the right stick, and must prove the game got it.

    Both arms of the last flicker comparison meant 'turn the camera' but only wrote SEQ,LX,LY,HOLD, so the
    right stick stayed centred and the run walked Link forward for thirty seconds instead -- off a cliff. The
    harness now parses six numbers and refuses a scene the game did not acknowledge with the axes it was sent.
    """

    def test_the_six_number_form_carries_the_right_stick(self):
        self.assertEqual(harness.parse_stick_spec('5,0,12000,9000,-4000,90'),
                         dict(seq=5, lx=0, ly=12000, rx=9000, ry=-4000, hold=90))

    def test_the_four_number_form_still_means_the_left_stick_only(self):
        spec = harness.parse_stick_spec('5,0,12000,90')
        self.assertEqual((spec['rx'], spec['ry']), (0, 0), 'the short form must leave the camera alone')

    def test_an_out_of_range_axis_is_refused_before_the_run(self):
        for entry in ('5,0,40000,0,0,90', '5,0,0,32768,0,90', '5,0,0,0,-32768,90'):
            with self.assertRaises(SystemExit, msg=entry):
                harness.parse_stick_spec(entry)

    def test_a_hold_the_game_would_drop_is_refused_before_the_run(self):
        for entry in ('5,0,0,0,0,0', f'5,0,0,0,0,{harness.MAX_STICK_HOLD + 1}', '5,0,0,0,0', 'x,0,0,0,0,90',
                      '5,0,0,0'):
            with self.assertRaises(SystemExit, msg=entry):
                harness.parse_stick_spec(entry)

    def test_the_ack_reader_recovers_stick_and_key_lines(self):
        log = ('[totk-input] FIFO ready\n'
               '[totk-input] seq=1 key=K frame=100 release=110\n'
               '[totk-input] seq=5 stick=(0,12000,0,0) frame=900 release=990\n'
               '[totk-input] seq=6 stick=(0,0,9000,-4000) frame=1000 release=1090\n'
               'some unrelated line\n')
        ack = harness.input_ack(log)
        self.assertEqual(ack['rejected'], 0)
        self.assertEqual([row for row in ack['accepted'] if 'axes' in row],
                         [dict(seq=5, axes=[0, 12000, 0, 0]), dict(seq=6, axes=[0, 0, 9000, -4000])])
        self.assertIn(dict(seq=1, key='K'), ack['accepted'])

    def test_a_scene_the_game_did_not_echo_with_the_right_axes_fails(self):
        spec = harness.parse_stick_spec('5,0,0,9000,-4000,90')
        walked_instead = '[totk-input] seq=5 stick=(0,9000,0,0) frame=900 release=990\n'
        with self.assertRaises(RuntimeError):
            harness.verify_input_ack(walked_instead, [spec])
        harness.verify_input_ack('[totk-input] seq=5 stick=(0,0,9000,-4000) frame=900\n', [spec])

    def test_a_rejected_line_fails_the_scene_not_the_whole_run_silently(self):
        spec = harness.parse_stick_spec('5,0,0,9000,0,90')
        log = ('[totk-input] seq=5 stick=(0,0,9000,0) frame=900\n'
               '[totk-input] rejected command\n')
        with self.assertRaises(RuntimeError) as caught:
            harness.verify_input_ack(log, [spec])
        self.assertIn('rejected 1 FIFO line', str(caught.exception))

    def test_the_written_line_is_the_language_the_game_parses(self):
        """The harness writes the four-axis line; a one-sided edit would land in the game's reject branch."""
        source = (ROOT / 'tools/deck_pool_ab.py').read_text()
        self.assertRegex(source, r"f'\{sequence\}:A,\{lx\},\{ly\},\{rx\},\{ry\}\*\{hold\}\\n'")
        self.assertNotIn("deck.stick(spec['seq'] + 1", source,
                         'the sequence must be sent as asked: the game requires a strictly newer one')

    def test_the_log_tail_read_stays_inside_its_budget(self):
        with tempfile.TemporaryDirectory() as name:
            log = Path(name) / 'launch.log'
            log.write_bytes(b'x' * 5000 + b'\n[totk-input] seq=9 stick=(0,0,1,0) frame=1\n')
            tail = harness.read_text_tail(log, 64)
            self.assertIn('seq=9', tail)
            self.assertLess(len(tail), 64)
            self.assertEqual(harness.read_text_tail(Path(name) / 'absent', 64), '')

    def test_the_ack_reader_survives_a_log_line_written_mid_line(self):
        """Taken from a Deck run: the game's log writer interleaves threads, so an ack can land mid-line.

        The pan2 case asked for a camera turn and the game echoed stick=(-9000,0,0,0), i.e. the old harness
        had moved the left stick; reading only whole lines would have missed the ack entirely.
        """
        log = ('[totk-gfx] [long frame] frame 3296 ([totk-input] seq=11 stick=(-9000,0,0,0) frame=3496 release=4396\n'
               '[totk-audio] w[totk-input] seq=12 stick=(9000,0,0,0) frame=4585 release=5485\n')
        ack = harness.input_ack(log)
        self.assertEqual([row['axes'] for row in ack['accepted'] if 'axes' in row],
                         [[-9000, 0, 0, 0], [9000, 0, 0, 0]])
        pan = [harness.parse_stick_spec('11,0,0,-9000,0,900'), harness.parse_stick_spec('12,0,0,9000,0,900')]
        with self.assertRaises(RuntimeError):
            harness.verify_input_ack(log, pan)

    def test_a_missing_game_log_says_the_scene_could_not_be_checked(self):
        spec = harness.parse_stick_spec('5,0,0,9000,0,90')
        with self.assertRaises(RuntimeError) as caught:
            harness.verify_input_ack('', [spec])
        self.assertIn('reported nothing', str(caught.exception))

    def test_an_oversized_log_is_refused_rather_than_read_in_part(self):
        with tempfile.TemporaryDirectory() as name:
            log = Path(name) / 'ultratears.log'
            log.write_bytes(b'x' * (harness.MAX_LOG_BYTES + 1))
            with self.assertRaises(RuntimeError):
                harness.read_text_tail(log, harness.MAX_LOG_BYTES)


class StickSequenceGateTest(unittest.TestCase):
    """The game only accepts a newer sequence number, so a scene cannot reuse the menu clicks."""

    def test_the_reserved_clicks_are_accounted_for(self):
        """The gate has to match the clicks the run actually sends, or a scene reuses one and the game drops it."""
        source = (ROOT / 'tools/deck_pool_ab.py').read_text()
        self.assertEqual(harness.MENU_CLICKS, len(harness.MENU_CAPTURES) + 1)
        self.assertIn('for seq, capture in enumerate(MENU_CAPTURES, 1):', source,
                      'the loop must send one click per capture, numbered from 1')
        self.assertIn('deck.send(MENU_CLICKS, args.confirm_key)', source,
                      'the load confirmation must use the last reserved sequence, not a literal')
        self.assertIn('deck.capture(capture)', source,
                      'each reserved click has to be screenshotted, or the run cannot say which menu it stuck on')

    def test_the_case_reports_the_scene_it_drove(self):
        """A reported scene is only meaningful together with the commands that produced it."""
        source = (ROOT / 'tools/deck_pool_ab.py').read_text()
        self.assertIn("sampling['scene_driving'] = dict(commands=driven", source)
        self.assertIn("wait_for_hold(child, sample_deadline, timing, start_frame, spec['hold'])", source,
                      'the hold has to be waited out on the game frame clock, not a wall-clock guess')


if __name__ == '__main__':
    unittest.main()
