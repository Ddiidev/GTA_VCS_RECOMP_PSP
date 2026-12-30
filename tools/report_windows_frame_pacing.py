#!/usr/bin/env python3
"""Summarize Windows VCSNative frame and GPU diagnostics as JSON."""

import argparse
from bisect import bisect_left
from collections import defaultdict, deque
import codecs
import csv
from itertools import pairwise
import json
import math
from pathlib import Path
import re
from statistics import fmean


SLOW_US = 33_330
TRACE = re.compile(r'\[(frame-time|ge-phase|gpu-time|gpu-memory|gpu-execution)\]\s+([^\[]*)')
FIELD = re.compile(r'\b(\w+)=(?:"[^"]*"|(\d+)(?=\s|$))')
CADENCE = re.compile(r'\[frame-cadence\]\s+event=(game|present)\s+timestamp_us=(\d+)\s+source=([\w-]+)')
STAGES = {
    'frame-time': {
        'limiter_pacing_ms': 'pacing_us',
        'vblank_thread_cpu_ms': 'vblank_thread_cpu_us',
        'vblank_thread_cpu_cycles': 'vblank_thread_cpu_cycles',
        'ge_thread_cpu_cycles': 'ge_thread_cpu_cycles',
        'guest_clock_idle_ms': 'guest_clock_idle_us',
        'guest_clock_poll_ms': 'guest_clock_poll_us',
        'guest_clock_starvation_ms': 'guest_clock_starvation_us',
        'guest_clock_late_correction_ms': 'guest_clock_late_us',
        'limiter_guest_target_ms': 'limiter_guest_target_us',
        'limiter_elapsed_since_anchor_ms': 'limiter_elapsed_since_anchor_us',
        'limiter_requested_wait_ms': 'limiter_wait_us',
        'limiter_wake_lateness_ms': 'limiter_wake_us',
        'limiter_finish_lateness_ms': 'limiter_finish_us',
        'limiter_already_late_ms': 'limiter_behind_us',
        'limiter_clipped_lead_ms': 'limiter_clipped_lead_us',
        'limiter_fallback_sleeps': 'limiter_fallbacks',
        'scheduler_idle_ms': 'scheduler_idle_us',
        'ge_list_work_ms': 'ge_us',
        'ge_async_last_wait_ms': 'ge_async_wait_us',
        'present_block_ms': 'present_us',
        'present_gpu_finish_ms': 'gpu_finish_us',
        'present_window_path_ms': 'window_path_us',
        'guest_cpu_estimate_ms': 'guest_cpu_us',
        'sce_io_read_ms': 'io_us',
        'mapped_disc_reads': 'disc_reads',
    },
    'ge-phase': {
        'ge_setup_ms': 'setup_us',
        'ge_texture_upload_ms': 'texupload_us',
        'ge_texture_lookup_ms': 'texlookup_us',
        'ge_texture_decode_ms': 'texdecode_us',
        'ge_texture_submit_ms': 'texsubmit_us',
        'ge_vertex_decode_ms': 'vdecode_us',
        'ge_model_index_ms': 'model_index_us',
        'ge_model_vertex_ms': 'model_vertex_us',
        'ge_legacy_vertex_ms': 'legacy_vertex_us',
        'ge_unaccounted_ms': 'list_us',
        'ge_primitive_ms': 'primitive_us',
        'ge_triangle_emit_ms': 'triangle_emit_us',
        'ge_primitive_other_ms': 'primitive_other_us',
        'ge_outside_primitive_ms': 'outside_primitive_us',
        'ge_direct_triangle_eligible': 'direct_tri_eligible',
        'ge_direct_triangle_selected': 'direct_tri_selected',
    },
    'gpu-time': {
        'gpu_backend_finish_frame_ms': 'finish_us',
        'gpu_fence_wait_ms': 'fence_us',
        'gpu_upload_flush_wait_ms': 'flush_wait_us',
        'gpu_acquire_ms': 'acquire_us',
        'gpu_submit_ms': 'submit_us',
        'gpu_queue_present_ms': 'queue_present_us',
        'gpu_readback_copy_ms': 'readback_copy_us',
        'gpu_queue_present_calls': 'present_calls',
        'gpu_texture_requests': 'tex_requests',
        'gpu_texture_cache_hits': 'tex_hits',
        'gpu_texture_uploads': 'tex_uploads',
        'gpu_texture_image_uploads': 'image_uploads',
        'gpu_texture_image_upload_bytes': 'image_upload_bytes',
        'gpu_vertex_upload_bytes': 'vertex_upload_bytes',
        'gpu_index_upload_bytes': 'index_upload_bytes',
        'gpu_image_memory_allocate_ms': 'image_memory_allocate_us',
        'vulkan_cache_prune_ms': 'vulkan_cache_prune_us',
        'vulkan_texture_object_reuses': 'vulkan_texture_object_reuses',
        'vulkan_inflight_release_ms': 'vulkan_inflight_release_us',
        'vulkan_pending_texture_ms': 'vulkan_pending_texture_us',
        'vulkan_retired_texture_drain_ms': 'vulkan_retired_texture_drain_us',
        'vulkan_retired_textures': 'vulkan_retired_textures',
        'vulkan_retired_texture_bytes': 'vulkan_retired_texture_bytes',
        'vulkan_retired_texture_descriptors': 'vulkan_retired_texture_descriptors',
        'dx12_present_accepted': 'dx12_present_accepted',
        'dx12_present_busy': 'dx12_present_busy',
        'vulkan_evicted_aliases': 'vulkan_evicted_aliases',
        'vulkan_evicted_last_image_refs': 'vulkan_evicted_last_refs',
        'gpu_texture_evictions': 'tex_evictions',
        'gpu_texture_resource_create_ms': 'tex_resource_us',
        'gpu_texture_resource_creates': 'tex_resource_calls',
    },
    'gpu-memory': {
        'gpu_local_usage_bytes': 'local_bytes',
        'gpu_local_budget_bytes': 'budget_bytes',
        'gpu_texture_cache_bytes': 'texture_bytes',
        'gpu_texture_cache_images': 'texture_count',
        'vulkan_texture_cache_allocated_bytes': 'vulkan_texture_allocated_bytes',
        'vulkan_texture_cache_entries': 'vulkan_texture_entries',
        'vulkan_texture_page_reserved_bytes': 'vulkan_texture_page_bytes',
        'vulkan_pooled_images_cumulative': 'vulkan_pooled_images',
        'vulkan_texture_page_resets_cumulative': 'vulkan_texture_page_resets',
        'vulkan_texture_pool_cursor_bytes': 'vulkan_texture_pool_cursor_bytes',
        'vulkan_texture_pool_live_bytes': 'vulkan_texture_pool_live_bytes',
        'vulkan_texture_pool_range_reuses_cumulative': 'vulkan_texture_pool_range_reuses',
        'vulkan_texture_pool_bound_bytes_cumulative': 'vulkan_texture_pool_bound_bytes',
        'vulkan_texture_pool_ineligible_cumulative': 'vulkan_texture_pool_ineligible',
        'vulkan_texture_pool_full_cumulative': 'vulkan_texture_pool_full',
        'vulkan_texture_pool_failed_cumulative': 'vulkan_texture_pool_failed',
        'gpu_framebuffer_targets': 'target_count',
        'gpu_texture_heap_reserved_bytes': 'texture_heap_bytes',
        'gpu_texture_reserve_hits_cumulative': 'reserve_hits',
        'gpu_placed_texture_creates_cumulative': 'placed_textures',
        'gpu_small_placed_texture_creates_cumulative': 'small_placed_textures',
        'gpu_texture_heap_page_resets': 'texture_heap_resets',
    },
}
CADENCE_STREAMS = ('native', 'presented')
PROCESS_FIELDS = ('cpu_percent', 'busiest_thread_cpu_percent', 'working_set_bytes', 'private_bytes',
                  'gpu_local_bytes', 'dedicated_vram_bytes')


def text_encoding(path):
    with path.open('rb') as log:
        bom = log.read(2)
    return 'utf-16' if bom in (codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE) else 'utf-8-sig'


def read_trace(path, start, end):
    traces = {kind: {} for kind in STAGES}
    previous = {kind: -1 for kind in STAGES}
    vblank_times = []
    cadence_times = defaultdict(list)
    gpu_execution_us = []
    paint_timings = []
    with path.open(encoding=text_encoding(path), errors='replace') as log:
        for line_number, line in enumerate(log, start=1):
            if line.startswith('[win32-paint-timing] '):
                paint_timings.append({key: int(value) for key, value in FIELD.findall(line) if value})
                continue
            for event, timestamp, source in CADENCE.findall(line):
                cadence_times[event, source].append(int(timestamp))
            for kind, payload in TRACE.findall(line):
                fields = {key: int(value) for key, value in FIELD.findall(payload) if value}
                if kind == 'ge-phase' and 'direct_tri_submitted' in fields:
                    fields.setdefault('direct_tri_selected', fields['direct_tri_submitted'])
                vblank = fields.get('vblank')
                if kind == 'gpu-execution':
                    # Several command lists can share a vblank. Fence completion is delayed.
                    if payload.strip() == 'unavailable':
                        continue
                    duration = fields.get('duration_us')
                    if vblank is None or duration is None:
                        raise ValueError(f'{path}:{line_number}: missing gpu-execution vblank or duration_us')
                    if (start is None or vblank >= start) and (end is None or vblank <= end):
                        gpu_execution_us.append(duration)
                    continue
                if vblank is None:
                    raise ValueError(f'{path}:{line_number}: missing {kind} vblank')
                if vblank <= previous[kind]:
                    raise ValueError(f'{path}:{line_number}: {kind} vblank {vblank} repeated or out of order. Supply one run per log.')
                previous[kind] = vblank
                if kind == 'frame-time' and 'timestamp_us' in fields:
                    timestamp = fields['timestamp_us']
                    if vblank_times and timestamp < vblank_times[-1][0]:
                        raise ValueError(f'{path}:{line_number}: frame-time timestamp decreased')
                    vblank_times.append((timestamp, vblank))
                if (start is None or vblank >= start) and (end is None or vblank <= end):
                    traces[kind][vblank] = fields
    return traces, vblank_times, cadence_times, gpu_execution_us, paint_timings


def trace_cadence(vblank_times, cadence_times, start, end):
    streams = {stream: {} for stream in CADENCE_STREAMS}
    if len(vblank_times) < 2:
        return streams
    timestamps, vblanks = zip(*vblank_times)
    for (event, source), events in cadence_times.items():
        stream = 'native' if event == 'game' else 'presented'
        intervals = []
        for sequence, (previous_time, event_time) in enumerate(pairwise(sorted(events)), start=1):
            index = bisect_left(timestamps, event_time)
            if index == 0 or index == len(timestamps) or event_time <= previous_time:
                continue
            vblank = vblanks[index]
            if start <= vblank <= end and vblanks[index - 1] == vblank - 1:
                intervals.append((sequence, vblank, event_time - previous_time))
        if intervals:
            streams[stream][source] = cadence(intervals)
    return streams


def csv_rows(path, required):
    with path.open(encoding=text_encoding(path), newline='') as log:
        rows = csv.DictReader(log)
        if not required.issubset(rows.fieldnames or []):
            raise ValueError(f'{path}: expected CSV columns {", ".join(sorted(required))}')
        yield from rows


def read_cadence(path, start, end):
    streams = {stream: [] for stream in CADENCE_STREAMS}
    if path is None:
        return streams
    for row in csv_rows(path, {'vblank', 'stream', 'sequence', 'interval_us'}):
        vblank = int(row['vblank'])
        sequence = int(row['sequence'])
        interval = int(row['interval_us'])
        stream = row['stream']
        if vblank < 0 or sequence < 0 or interval <= 0 or stream not in streams:
            raise ValueError(f'{path}: expected nonnegative vblank/sequence, positive interval_us and native/presented stream')
        if start <= vblank <= end:
            streams[stream].append((sequence, vblank, interval))
    for events in streams.values():
        events.sort()
        if any(current[0] == following[0] or current[1] > following[1]
               for current, following in pairwise(events)):
            raise ValueError(f'{path}: each stream needs unique sequences in vblank order')
    return streams


def read_process(path, start, end):
    fields = {field: [] for field in PROCESS_FIELDS}
    if path is None:
        return fields
    for row in csv_rows(path, {'vblank'}):
        vblank = int(row['vblank'])
        if start <= vblank <= end:
            for field, values in fields.items():
                value = row.get(field)
                if value:
                    number = float(value) if field.endswith('_percent') else int(value)
                    if not math.isfinite(number) or number < 0:
                        raise ValueError(f'{path}: invalid {field} at vblank {vblank}')
                    values.append(number)
    return fields


def summary(values):
    if not values:
        return None
    ordered = sorted(values)
    result = {'samples': len(ordered), 'mean': fmean(ordered), 'max': ordered[-1]}
    for percentile in (50, 95, 99):
        index = (len(ordered) - 1) * percentile / 100
        lower, upper = math.floor(index), math.ceil(index)
        result[f'p{percentile}'] = ordered[lower] + (ordered[upper] - ordered[lower]) * (index - lower)
    return result


def milliseconds(values):
    return summary([value / 1000 for value in values])


def slow_runs(events, threshold):
    runs = []
    for sequence, vblank, interval in events:
        if interval <= threshold:
            continue
        if runs and sequence == runs[-1]['last_sequence'] + 1:
            runs[-1]['last_sequence'] = sequence
            runs[-1]['last_vblank'] = vblank
            runs[-1]['intervals'] += 1
        else:
            runs.append(dict(first_sequence=sequence, last_sequence=sequence, first_vblank=vblank,
                             last_vblank=vblank, intervals=1))
    return runs


def cadence(events):
    if not events:
        return None
    intervals = [interval for _, _, interval in events]
    runs = slow_runs(events, SLOW_US)
    worst_count = math.ceil(len(intervals) / 100)
    slow_count = sum(run['intervals'] for run in runs)
    def longest(streaks):
        return max(streaks, key=lambda run: run['intervals'], default=None)

    return {
        'interval_ms': milliseconds(intervals),
        'mean_fps': 1_000_000 / fmean(intervals),
        'one_percent_low_fps': 1_000_000 / fmean(sorted(intervals, reverse=True)[:worst_count]),
        'over_33_33_ms': slow_count,
        'over_33_33_ms_percent': 100 * slow_count / len(intervals),
        'slow_streaks': len(runs),
        'longest_slow_streak': longest(runs),
        'longest_streak_over_25_ms': longest(slow_runs(events, 25_000)),
        'sequence_gaps': sum(following[0] - current[0] - 1 for current, following in pairwise(events)),
    }


def stage_summaries(traces, slow_vblanks):
    result = {}
    for kind, metrics in STAGES.items():
        rows = traces[kind]
        for label, key in metrics.items():
            summarize = milliseconds if key.endswith('_us') else summary
            result[label] = {
                'all': summarize([fields[key] for fields in rows.values() if key in fields]),
                'slow_host_vblanks': summarize([rows[vblank][key] for vblank in slow_vblanks
                                                if vblank in rows and key in rows[vblank]]),
            }
    return result


def queue_present_summary(gpu_rows):
    rows = [row for row in gpu_rows if 'present_calls' in row]
    if not rows:
        return None
    attempted = [row for row in rows if row['present_calls'] > 0]
    durations = [row['queue_present_us'] for row in attempted if 'queue_present_us' in row]
    measured = len(durations) == len(attempted)
    return {
        'attempts': sum(row['present_calls'] for row in rows),
        'dx12_accepted': sum(row['dx12_present_accepted'] for row in rows)
        if all('dx12_present_accepted' in row for row in rows) else None,
        'dx12_busy': sum(row['dx12_present_busy'] for row in rows)
        if all('dx12_present_busy' in row for row in rows) else None,
        'vblanks_over_33_33_ms': sum(duration > SLOW_US for duration in durations) if measured else None,
        'worst_vblank_ms': max(durations) / 1000 if measured and durations else None,
    }


def window_paint_summary(paint_timings, vblank_times, start, end):
    if not paint_timings or not vblank_times:
        return None
    timestamps, vblanks = zip(*vblank_times)
    rows = []
    for fields in paint_timings:
        if 'timestamp_us' not in fields or 'total_us' not in fields:
            continue
        index = bisect_left(timestamps, fields['timestamp_us'])
        if 0 < index < len(vblanks) and start <= vblanks[index] <= end:
            rows.append(dict(fields, ending_vblank=vblanks[index]))
    if not rows:
        return None

    phases = ('frame_age', 'begin', 'lock', 'stretch', 'blit', 'end', 'total')
    return {
        'phases_ms': {phase: milliseconds([row[phase + '_us'] for row in rows if phase + '_us' in row])
                      for phase in phases},
        'slow_paints': sum(row['total_us'] > SLOW_US for row in rows),
        'coalesced_frames': sum(max(0, row['seq'] - row['previous_seq'] - 1) for row in rows
                               if row.get('copied') and row.get('previous_seq') and 'seq' in row),
        'worst_paint': max(rows, key=lambda row: row['total_us']),
    }


def thread_cpu_summary(frames):
    """Aggregate matching intervals. Windows CPU ticks are coarse relative to one frame."""
    samples = wall = cpu = 0
    for row in frames.values():
        elapsed = row.get('frame_us', 0)
        active = row.get('vblank_thread_cpu_us')
        if elapsed > 0 and active is not None and active >= 0:
            samples += 1
            wall += elapsed
            cpu += active
    if not samples:
        return None
    return dict(samples=samples, wall_seconds=wall / 1e6, cpu_seconds=cpu / 1e6,
                mean_cpu_ms_per_vblank=cpu / samples / 1000,
                busy_percent_of_one_thread=100 * cpu / wall if wall >= 1_000_000 else None)


def guest_clock_summary(frames):
    """Compare paired PSP and host intervals, independently of presentation FPS."""
    return _clock_summary(((vb, row.get('frame_us', 0), row.get('guest_us'))
                           for vb, row in frames.items()), 'guest_seconds')


def game_clock_summary(frames):
    """Compare consecutive, unscaled PAL timer samples with host time."""
    def intervals():
        previous_vb = previous_ms = None
        for vb, row in frames.items():
            ms = row.get('pal_game_ms')
            wall = row.get('frame_us', 0)
            # The Windows pause overlay suspends the PSP between two vblanks.
            # A menu gap must not count as a slow game clock.
            paused = wall > 100_000 and row.get('guest_us', wall) * 2 < wall
            if (ms is not None and previous_ms is not None and vb == previous_vb + 1
                    and 0 <= ms - previous_ms <= 60 and not paused):
                # At 120 Hz two vblanks can share one game update. Include both.
                yield vb, wall, (ms - previous_ms) * 1000
            previous_vb, previous_ms = vb, ms
    return _clock_summary(intervals(), 'game_seconds')


def _clock_summary(intervals, seconds_key):
    window = deque()
    previous = fastest = None
    samples = wall_total = guest_total = wall = guest = 0
    for vb, host_us, guest_us in intervals:
        if previous is None or vb != previous + 1:
            window.clear()
            wall = guest = 0
        if host_us <= 0 or guest_us is None:
            previous = None
            continue
        previous = vb
        samples += 1
        wall_total += host_us
        guest_total += guest_us
        wall += host_us
        guest += guest_us
        window.append((vb, host_us, guest_us))
        # Use the shortest contiguous set ending here that spans at least
        # three real seconds. A limit change can alter the vblank frequency.
        while wall - window[0][1] >= 3_000_000:
            _, drop_host, drop_guest = window.popleft()
            wall -= drop_host
            guest -= drop_guest
        if wall >= 3_000_000 and (fastest is None or guest / wall > fastest['speed_ratio']):
            fastest = {'first_vblank': window[0][0], 'last_vblank': vb, 'host_seconds': wall / 1e6,
                       seconds_key: guest / 1e6, 'speed_ratio': guest / wall}
    if not samples:
        return None
    return {'samples': samples, 'host_seconds': wall_total / 1e6, seconds_key: guest_total / 1e6,
            'drift_seconds': (guest_total - wall_total) / 1e6, 'speed_ratio': guest_total / wall_total,
            'fastest_three_seconds': fastest}


def report(path, start, end, cadence_path, process_path):
    traces, vblank_times, cadence_times, gpu_execution_us, paint_timings = read_trace(path, start, end)
    host = [(vblank, vblank, row['frame_us']) for vblank, row in traces['frame-time'].items()
            if row.get('frame_us', 0) > 0]
    if not host:
        raise ValueError(f'{path}: no positive [frame-time] frame_us in the selected window')
    start = host[0][1] if start is None else start
    end = host[-1][1] if end is None else end
    # Never combine a native interval and an upscaled or interpolated interval.
    # Keep clocks and texture diagnostics available even for a mixed window.
    excluded = [vb for vb, row in traces['frame-time'].items() if row.get('native_render') == 0]
    streams = {'native': {}, 'presented': {}}
    if not excluded:
        streams = trace_cadence(vblank_times, cadence_times, start, end)
        for stream, events in read_cadence(cadence_path, start, end).items():
            if events:
                streams[stream]['external_csv'] = cadence(events)
    process = read_process(process_path, start, end)
    slow_vblanks = {vblank for _, vblank, interval in host if interval > SLOW_US}
    return {
        'log': str(path),
        'vblank_window': [start, end],
        'expected_host_intervals': end - start + 1,
        'fps_excluded': (dict(first_vblank=excluded[0], last_vblank=excluded[-1], count=len(excluded))
                         if excluded else None),
        'host_vblank_cadence': None if excluded else cadence(host),
        'guest_clock': guest_clock_summary(traces['frame-time']),
        'game_clock': game_clock_summary(traces['frame-time']),
        'vblank_thread_cpu': thread_cpu_summary(traces['frame-time']),
        'native_frame_cadence_by_source': streams['native'] or None,
        'presented_frame_cadence_by_source': streams['presented'] or None,
        'queue_present': queue_present_summary(traces['gpu-time'].values()),
        'win32_paint': window_paint_summary(paint_timings, vblank_times, start, end),
        'timing_stages': stage_summaries(traces, slow_vblanks),
        'process_samples': {field: summary(values) for field, values in process.items()},
        'gpu_execution_ms': milliseconds(gpu_execution_us),
    }


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog='Capture stderr with PSPRECOMP_FRAME_TIME_DIAG=1, PSPRECOMP_FRAME_CPU_DIAG=1, '
               'PSPRECOMP_GPU_TIMING_DIAG=1 '
               'and PSPRECOMP_FRAME_CADENCE_DIAG=1 to collect the timing streams in a single log.',
    )
    parser.add_argument('baseline', type=Path, help='Game stderr from PSPRECOMP_FRAME_TIME_DIAG')
    parser.add_argument('candidate', type=Path, nargs='?', help='Optional second run in the same scene')
    parser.add_argument('--start-vblank', type=int, help='First included vblank')
    parser.add_argument('--end-vblank', type=int, help='Last included vblank')
    for role in ('baseline', 'candidate'):
        parser.add_argument(f'--{role}-cadence', type=Path,
                            help='Optional CSV vblank,stream,sequence,interval_us from an aligned measurement. '
                                 'Streams are native (real frame completions) and presented (all displayed frames).')
        parser.add_argument(f'--{role}-process', type=Path,
                            help=f'Optional CSV keyed by vblank with columns {", ".join(PROCESS_FIELDS)}')
    args = parser.parse_args()
    start, end = args.start_vblank, args.end_vblank
    if (start is None) != (end is None) or (start is not None and not 0 <= start <= end):
        parser.error('provide both window bounds in nonnegative ascending order')
    if args.candidate and start is None:
        parser.error('A/B requires an explicit shared inclusive vblank window')
    if not args.candidate and (args.candidate_cadence or args.candidate_process):
        parser.error('candidate sample files require a candidate trace')

    result = {'method': {
        'interval_window': 'The bounds include the ending vblank of each interval. A/B scene alignment is supplied by the caller.',
        'host_vblank_cadence': '[frame-time] frame_us measures elapsed host time between guest vblank calls.',
        'fps_excluded': 'If any selected DX12 row is marked non-native, all FPS results are withheld. Select a native range. Older logs without native_render require manual configuration checks.',
        'game_clock': 'PAL game milliseconds over adjacent, regular game updates including repeated samples at 120 Hz. Missing samples, resets and menu gaps split windows. A specific mission can have independent pause rules.',
        'guest_clock': 'PSP guest_us divided by host frame_us across paired intervals. A ratio of 1 means real time. Positive drift indicates a faster PSP clock. The fastest window spans at least three contiguous seconds. Select gameplay without menu pauses. Mission scripts can pause or scale time independently.',
        'native_and_presented_cadence': 'Uses consecutive [frame-cadence] timestamps by source, assigned to the next [frame-time] boundary. The presentation clock is taken at application submit or paint. An external CSV can supply aligned intervals.',
        'timing_stages': 'Stages can overlap. Guest CPU is residual wall time. Optional vblank thread CPU is kernel plus user execution time under PSPRECOMP_FRAME_CPU_DIAG. CPU cycle fields are raw counts for the vblank thread and the threads executing GE lists. GE async wait is its last observed wait. sceIoRead covers only the measured read calls.',
        'gpu_timing': '[gpu-time] from PSPRECOMP_GPU_TIMING_DIAG measures host backend call times and waits. Vulkan pending texture time includes resource creation and any upload flush wait inside the loop.',
        'gpu_execution': '[gpu-execution] times the final graphics submission, including its texture copies and rendering. DX12 includes composition before DXGI Present, with separate frame generation outside the interval. Vulkan includes frame readback and any frame generation work in the submitted command buffer.',
        'gpu_memory': '[gpu-memory] samples DXGI local-segment process usage and budget at their own vblanks.',
        'process_samples': 'Sample summaries use the supplied CPU normalization and byte counters.',
        'vblank_thread_cpu': 'Kernel plus user time for the vblank thread over matching wall intervals. '
                              'Percent uses one logical processor as 100% and requires at least one second. '
                              'Several vblanks may contribute to a game frame.',
        'percentiles': 'Linear interpolation. The 1% low is the inverse mean of the slowest ceil(n / 100) intervals.',
        'availability': 'null indicates no measurement. Streaks require consecutive sequence numbers.',
    }}
    try:
        result['baseline'] = report(args.baseline, start, end, args.baseline_cadence, args.baseline_process)
        if args.candidate:
            result['candidate'] = report(args.candidate, start, end, args.candidate_cadence, args.candidate_process)
            result['both_host_windows_complete'] = all(
                result[role]['host_vblank_cadence'] is not None and
                result[role]['host_vblank_cadence']['interval_ms']['samples'] == end - start + 1
                for role in ('baseline', 'candidate')
            )
    except (OSError, ValueError, TypeError, csv.Error) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
