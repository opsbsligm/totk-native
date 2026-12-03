"""Flicker forensics: read the per-render-target luminance of a frame window out of the game's own log.

The runtime writes one `[dump-lum]` line per render target of each frame in the window (TOTK_LUMLOG_JUMP_DUMP
with TOTK_LUMLOG_JUMP_SERIES). One frame's picture says the screen looked wrong; these lines say which output
move first, and the pair (mean, share near-black) tells a target that genuinely dimmed apart from one that lost
its contents to black - a distinction that has already sent this hunt down the wrong path once.

usage: python tools/dev_lum_series.py <ultratears.log> [--threshold 0.02] [--first-only]
"""
import argparse
import re
from collections import defaultdict

# [dump-lum] 3496 target 4118 fmt 0x25 1280x720 mean 0.2481 black 0.004
DUMP = re.compile(r'\[dump-lum\] (?P<frame>\d+) target (?P<serial>\d+) fmt (?P<fmt>0x[0-9a-f]+) '
                  r'(?P<size>\d+x\d+) mean (?P<mean>-?[\d.]+) black (?P<black>[\d.]+)')
SERIES = re.compile(r'\[lum-series\] window open at present (?P<frame>\d+): (?P<frames>\d+) frames')
JUMPED = re.compile(r'\[lum\] present (?P<frame>\d+):.*lower half (?P<low>-?[\d.]+)')
# The marker is required, not optional: with `.*` before it, an optional group would match the empty string at the
# end of any such line and every complete dump would be filed as a short one.
BUDGET = re.compile(r'dumped (?P<count>\d+) render targets \(budget reached: [^)]*\)')


def parse(text):
    """{frame: {serial: dict(size, fmt, mean, black)}} plus the window and what the probe said about itself."""
    targets = defaultdict(dict)
    sizes = {}
    for line in text.splitlines():
        m = DUMP.search(line)
        if m:
            serial = int(m['serial'])
            sizes[serial] = (m['size'], m['fmt'])
            targets[int(m['frame'])][serial] = dict(mean=float(m['mean']), black=float(m['black']))
    windows = [dict(frame=int(m['frame']), frames=int(m['frames'])) for m in SERIES.finditer(text)]
    low = {int(m['frame']): float(m['low']) for m in JUMPED.finditer(text)}
    short = [int(m['count']) for m in BUDGET.finditer(text)]
    return dict(targets=dict(targets), sizes=sizes, windows=windows, low=low, short=short)


def compare(parsed, threshold):
    """One row per (frame, target) whose mean moved past the threshold since that target's previous frame.

    A target that only appears in one frame cannot be compared, and a frame where the read-back budget ran out
    lists fewer targets than its neighbours - both say so rather than reading as "nothing moved".
    """
    rows = []
    frames = sorted(parsed['targets'])
    seen = {}
    for frame in frames:
        for serial, value in sorted(parsed['targets'][frame].items()):
            before = seen.get(serial)
            seen[serial] = value
            if before is None:
                continue
            delta = value['mean'] - before['mean']
            if abs(delta) < threshold:
                continue
            size, fmt = parsed['sizes'][serial]
            rows.append(dict(frame=frame, serial=serial, size=size, fmt=fmt, before=before['mean'],
                             after=value['mean'], delta=delta, black_before=before['black'],
                             black_after=value['black']))
    return rows


def classify(row):
    """Dimming keeps its colour and its contrast; a lost target goes dark nearly everywhere at once."""
    if row['black_after'] - row['black_before'] > 0.5:
        return 'lost contents'        # most of the target crossed to near-black: cleared, aliased, or not drawn
    if row['delta'] < 0:
        return 'dimmed'
    return 'brightened'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--threshold', type=float, default=0.02,
                    help='mean luma change worth reporting (the picture is Reinhard-mapped, so 0.02 is visible)')
    ap.add_argument('--first-only', action='store_true', help='only the earliest move in each window')
    args = ap.parse_args()

    try:
        text = open(args.log, encoding='utf-8', errors='replace').read()
    except OSError as error:
        print(f'{args.log}: {error.strerror}')
        return 1
    parsed = parse(text)
    if not parsed['targets']:
        print('no [dump-lum] lines: run with TOTK_LUMLOG_JUMP_DUMP=1 and TOTK_LUMLOG_JUMP_SERIES=<frames>')
        return 1
    for window in parsed['windows']:
        print(f"window at present {window['frame']}: {window['frames']} frames follow")
    if parsed['short']:
        print(f"budget reached in {len(parsed['short'])} frame(s): later targets of those frames have no line")

    rows = compare(parsed, args.threshold)
    frames = sorted(parsed['targets'])
    print(f"{len(frames)} frame(s) with per-target numbers: {', '.join(str(f) for f in frames)}")
    if not rows:
        print(f"nothing moved past {args.threshold}: the jump is not in these targets")
        return 0
    if args.first_only:
        rows = rows[:1]
    print(f"{'frame':>7} {'target':>7} {'size':>10} {'mean':>16} {'delta':>8} {'black':>13}  what")
    for row in rows:
        print(f"{row['frame']:>7} {row['serial']:>7} {row['size']:>10} "
              f"{row['before']:7.4f} -> {row['after']:6.4f} {row['delta']:+8.4f} "
              f"{row['black_before']:5.3f}->{row['black_after']:5.3f}  {classify(row)}")
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
