#!/usr/bin/env python3
"""Classify abc_probe A/B/C/D/E logs for the E2 regression.

A round passes only if every sampled token (w = right after submit, s2 = +50 ms)
carries this round's colour on the expected path:
  A clear only            -> centre C<i>, corner C<i>
  B fullscreen draw       -> D<i>, D<i>
  C small triangle        -> D<i>, C<i>
  D clear + dummy draw    -> C<i>, C<i>
  E split submission      -> C<i>, C<i>
A token equal to the previous round's colour marks a stale (LAG) result; anything
else that is current on the expected path is MIXED, otherwise OTHER.
"""
import glob
import re
import sys
from collections import Counter

LINE = re.compile(r'^round (\d+) ([A-E]) w=(\S+),(\S+) s1=(\S+),(\S+) s2=(\S+),(\S+)')
FAILED = re.compile(r'^SUBMIT_FAILED round=(\d+)')
TOK = re.compile(r'^([CD])(\d+)$')
EXPECT = {'A': ('C', 'C'), 'B': ('D', 'D'), 'C': ('D', 'C'),
          'D': ('C', 'C'), 'E': ('C', 'C')}


def dec(t):
    m = TOK.match(t)
    return (m.group(1), int(m.group(2))) if m else (None, None)


def classify(tokens, i, exp):
    """PASS / LAG / CURRENT-MIXED / OTHER for one round."""
    pairs = [dec(tokens[0]), dec(tokens[1]), dec(tokens[2]), dec(tokens[3])]
    want = [exp[0], exp[1], exp[0], exp[1]]
    if all(p == (w, i) for p, w in zip(pairs, want)):
        return 'PASS'
    if all(p == (w, i - 1) for p, w in zip(pairs, want)):
        return 'LAG1'
    cur = sum(1 for p, w in zip(pairs, want) if p == (w, i))
    prev = sum(1 for p, w in zip(pairs, want) if p == (w, i - 1))
    if cur and not prev:
        return 'MIXED'
    if cur and prev:
        return 'PARTIAL'
    return 'OTHER'


def main():
    base = sys.argv[1] if len(sys.argv) > 1 else '.'
    for g in 'ABCDE':
        cnt = Counter()
        procs = hangs = failed = 0
        for path in sorted(glob.glob(f'{base}/{g}/*.log')):
            procs += 1
            rounds = {}
            for line in open(path, errors='replace'):
                m = LINE.match(line)
                if m:
                    rounds[int(m.group(1))] = (m.group(3), m.group(4),
                                               m.group(7), m.group(8))
                    continue
                if FAILED.match(line):
                    failed += 1
            if len(rounds) != 40:
                hangs += 1
            for i, toks in rounds.items():
                cnt[classify(toks, i, EXPECT[g])] += 1
        n = sum(cnt.values())
        pct = (100.0 * cnt['PASS'] / n) if n else 0.0
        print(f'{g}: procs={procs} rounds={n} PASS={cnt["PASS"]} ({pct:.1f}%) '
              f'LAG1={cnt["LAG1"]} MIXED={cnt["MIXED"]} PARTIAL={cnt["PARTIAL"]} '
              f'OTHER={cnt["OTHER"]} hangs={hangs} submit_failed={failed}')


if __name__ == '__main__':
    main()
