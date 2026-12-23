#!/usr/bin/env python3
"""Summarize or compare diagnostics files (profile-*.jsonl) written with diagnostics=1 or SOTR_PROFILE=1..3.

  tools/profile.py run.jsonl --from 48 --to 65
  tools/profile.py after.jsonl --compare before.jsonl --from 48 --to 65 --json summary.json
  tools/profile.py run.jsonl --ab --from 48     # one session with SOTR_AB=<frames>: feature on (0) against off (1)
"""
import argparse
import json
import statistics
from collections import defaultdict


def load(path, start, end, variant=None, epoch=None):
    segments = [json.loads(line) for line in open(path) if line.strip().endswith('}')]
    if epoch is not None and segments and 'epoch' in segments[0]:
        shift = epoch - segments[0]['epoch']
        start, end = start + shift, end + shift
    segments = [s for s in segments if s['t0'] >= start and s['t1'] <= end and variant in (None, s['variant'])]
    frames = sum(s['frames'] for s in segments)
    if not frames:
        raise SystemExit(f'{path}: no segment lies inside {start}..{end} s')
    mean = lambda get: sum(get(s) * s['frames'] for s in segments) / frames
    passes = defaultdict(lambda: defaultdict(float))
    for s in segments:
        for p in s['passes']:
            row = passes[p['name']]
            for key, value in p.items():
                if key == 'worst_ms':
                    row[key] = max(row[key], value)
                elif key != 'name':
                    row[key] += value * s['frames'] / frames
    result = {
        'file': str(path) + ('' if variant is None else f' variant {variant}'), 'seconds': [segments[0]['t0'], segments[-1]['t1']], 'frames': frames,
        'render': segments[-1]['render'], 'output': segments[-1]['output'], 'settings': segments[-1]['settings'],
        'rendered_fps': 1000 / mean(lambda s: s['frame_ms']['mean']), 'generated_fps': mean(lambda s: s['fps']['generated']),
        'p99_ms': max(s['frame_ms']['p99'] for s in segments), 'gpu_ms': mean(lambda s: s['gpu_ms']),
        'gpu_ms_segments': [[s['t0'], s['gpu_ms']] for s in segments], 'record_ms': mean(lambda s: s['record_ms']),
        'stall_ms': {k: mean(lambda s: s['stall_ms'][k]) for k in segments[0]['stall_ms']},
        'per_frame': {k: mean(lambda s: s['per_frame'][k]) for k in segments[0]['per_frame']},
        'memory_mb': segments[-1]['memory_mb'], 'passes': {k: dict(v) for k, v in passes.items()}}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('file')
    p.add_argument('--compare', help='earlier file; prints the change per pass')
    p.add_argument('--ab', action='store_true', help='compare the two variants of one session')
    p.add_argument('--from', dest='start', type=float, default=0)
    p.add_argument('--to', dest='end', type=float, default=1e9)
    p.add_argument('--epoch', type=float, help='monotonic second that --from and --to count from; default: first present')
    p.add_argument('--top', type=int, default=40)
    p.add_argument('--json', help='write the merged numbers here')
    args = p.parse_args()
    new = load(args.file, args.start, args.end, 0 if args.ab else None, args.epoch)
    old = load(args.file, args.start, args.end, 1, args.epoch) if args.ab else load(args.compare, args.start, args.end) if args.compare else None
    for r in (old, new):
        if not r:
            continue
        print(f"{r['file']}: {r['frames']} frames, {r['render'][0]}x{r['render'][1]} -> {r['output'][0]}x{r['output'][1]}, "
              f"{r['rendered_fps']:.1f} rendered FPS, GPU {r['gpu_ms']:.2f} ms, recording {r['record_ms']:.2f} ms over all threads")
        print('  waits per frame (ms):', ', '.join(f'{k} {v:.2f}' for k, v in r['stall_ms'].items() if v >= .005) or 'none')
        print('  per frame:', ', '.join(f'{k} {v:,.0f}' for k, v in r['per_frame'].items() if v >= .5))
    if args.ab:
        a, b = ([ms for _, ms in r['gpu_ms_segments']] for r in (old, new))
        spread = lambda v: f'{statistics.mean(v):.3f} ms +- {statistics.stdev(v) if len(v) > 1 else 0:.3f} over {len(v)} segments'
        print(f'GPU frame time: off {spread(a)}, on {spread(b)}')
        # The scene changes along the way. Compare every segment with the mean of its neighbours of the other variant.
        rows = sorted([(t, ms, -1) for t, ms in old['gpu_ms_segments']] + [(t, ms, 1) for t, ms in new['gpu_ms_segments']])
        pairs = [on * (y - (x + z) / 2) for (_, x, p), (_, y, on), (_, z, q) in zip(rows, rows[1:], rows[2:]) if p == q == -on]
        if len(pairs) > 1:
            error = 1.96 * statistics.stdev(pairs) / (len(pairs) / 2) ** .5
            print(f'Change with the feature on: {statistics.mean(pairs):+.3f} ms +- {error:.3f} (95%, {len(pairs)} neighbouring segments)')
    names = sorted(new['passes'], key=lambda n: -new['passes'][n]['ms'])
    if old:
        change = lambda n: new['passes'].get(n, {}).get('ms', 0) - old['passes'].get(n, {}).get('ms', 0)
        names = sorted(set(new['passes']) | set(old['passes']), key=lambda n: -abs(change(n)))
        print(f"{'before':>8} {'after':>8} {'change':>8}  pass")
        for n in names[:args.top]:
            print(f"{old['passes'].get(n, {}).get('ms', 0):8.3f} {new['passes'].get(n, {}).get('ms', 0):8.3f} {change(n):+8.3f}  {n}")
    else:
        print(f"{'ms':>8} {'worst':>8} {'count':>7} {'draws':>7} {'triangles':>10}  pass")
        for n in names[:args.top]:
            q = new['passes'][n]
            print(f"{q['ms']:8.3f} {q['worst_ms']:8.2f} {q['per_frame']:7.2f} {q.get('draws', 0):7.0f} {q.get('triangles', 0):10,.0f}  {n}")
            if 'vertex_invocations' in q:
                print(' ' * 36 + ', '.join(f'{k} {q[k]:,.0f}' for k in ('input_primitives', 'vertex_invocations', 'clip_input', 'clip_output', 'fragment_invocations')))
        rest = sum(new['passes'][n]['ms'] for n in names[args.top:])
        if rest:
            print(f'{rest:8.3f} {"":8} {"":7} {"":7} {"":10}  {len(names) - args.top} more passes')
    if args.json:
        with open(args.json, 'w') as f:
            json.dump({'after': new, 'before': old} if old else new, f, indent=1)


main()
