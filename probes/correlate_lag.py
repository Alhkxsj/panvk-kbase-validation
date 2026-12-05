#!/usr/bin/env python3
"""Correlate a present_probe run with a window capture to measure display lag.

present_probe clears frame i to a colour encoding (i % 16, (i // 16) % 16) in
16 steps of 17, then reads the image back and presents it.  capture_window
records the dominant window colour.  Mapping that colour back to an index tells
us which frame the window is showing; comparing with the newest frame already
submitted at that instant gives the display lag in frames.

  lag == 0      the window shows the newest submitted frame
  lag >= 1      the window shows an older frame (stale content on screen)

Usage: ./correlate_lag.py <probe.frames> <capture.txt>
"""
import re
import sys
from collections import Counter

FRAME = re.compile(r'^FRAME (\d+) ts_us=(\d+) expect=(\w+) readback=(\w+) got=(\w+)')
CAPTURE = re.compile(r'^CAPTURE t_ms=(\d+) w=\d+ h=\d+ dom=\S+ cdom=\S+ chg=\S+ '
                     r'colors=(\d+) hash=\S+ domcol=(\w{6})')


def srgb8(l):
    if l <= 0.0031308:
        v = 12.92 * l
    else:
        v = 1.055 * (l ** (1.0 / 2.4)) - 0.055
    i = int(v * 255.0 + 0.5)
    return max(0, min(255, i))


def build_table():
    """index -> (r_bucket, g_bucket) after the capture's 5-bit quantisation."""
    table = {}
    for idx in range(256):
        r = (idx % 16) * 17
        g = ((idx // 16) % 16) * 17
        er = srgb8(r / 255.0) >> 3
        eg = srgb8(g / 255.0) >> 3
        table[(er, eg)] = idx
    return table


def main():
    frames_path, capture_path = sys.argv[1], sys.argv[2]
    table = build_table()

    frames = []
    for line in open(frames_path, errors='replace'):
        m = FRAME.match(line)
        if m:
            frames.append((int(m.group(1)), int(m.group(2)) // 1000,
                           m.group(4) == 'OK'))
    if not frames:
        print('no probe frames')
        return

    caps = []
    for line in open(capture_path, errors='replace'):
        m = CAPTURE.match(line)
        if m:
            caps.append((int(m.group(1)), int(m.group(2)), m.group(3)))
    if not caps:
        print('no captures')
        return

    # newest submitted frame index at or before each capture timestamp
    lag = Counter()
    unmatched = 0
    missing = 0
    detail = []
    mdetail = []
    fi = 0
    for t_ms, colors, domcol in caps:
        while fi + 1 < len(frames) and frames[fi + 1][1] <= t_ms:
            fi += 1
        latest = frames[fi][0]
        rr = int(domcol[0:2], 16)
        rg = int(domcol[2:4], 16)
        rb = int(domcol[4:6], 16)
        if rr < 8 and rg < 8 and rb < 8:
            # black sentinel: the draw is missing from the presented image
            missing += 1
            if len(mdetail) < 6:
                mdetail.append((t_ms, latest, domcol))
            continue
        dr = rr >> 3
        dg = rg >> 3
        idx = table.get((dr, dg))
        if idx is None:
            unmatched += 1
            continue
        d = (latest % 256 - idx) % 256
        if d > 128:
            d -= 256
        lag[d] += 1
        if len(detail) < 6:
            detail.append((t_ms, latest, idx, d))

    total = sum(lag.values())
    stale = sum(v for k, v in lag.items() if k >= 1)
    ahead = sum(v for k, v in lag.items() if k < 0)
    print(f'probe_frames={len(frames)} captures={len(caps)} matched={total} '
          f'unmatched={unmatched} draw_missing={missing}')
    if missing:
        print(f'draw missing on screen: {missing}/{len(caps)} = '
              f'{100.0*missing/len(caps):.1f}%')
        for row in mdetail:
            print('  missing sample t_ms=%d latest=%d domcol=%s' % row)
    print(f'lag distribution (frames): '
          + ' '.join(f'{k}:{v}' for k, v in sorted(lag.items())))
    if total:
        print(f'lag==0 (window current) : {lag.get(0,0)}/{total} = '
              f'{100.0*lag.get(0,0)/total:.1f}%')
        print(f'lag>=1 (window stale)   : {stale}/{total} = '
              f'{100.0*stale/total:.1f}%')
        print(f'lag<0  (window ahead)   : {ahead}/{total}')
        worst = max(lag) if lag else 0
        print(f'worst lag = {worst} frames')
    for row in detail:
        print('  sample t_ms=%d latest=%d shown=%d lag=%d' % row)


if __name__ == '__main__':
    main()
