#!/usr/bin/env python3
"""Times JetStream 3 programs in two or more builds of pechka (or libscript) and in Bun.

usage: bun_compare.py PROGRAMS OUT.json NAME=BINARY [NAME=BINARY ...] [--cpus 15-19] [--rounds 3] [--only a,b]

PROGRAMS is the directory that jetstream.py writes. A program runs through launch.cjs there, as a script and not as a module. An engine
whose name starts with "libscript" runs it directly.
The engines take turns, and each round starts with another one. The table gives the time of each engine over that of the last
one, from the best round: the first iteration, the later ones (the median of the second half) and the whole run.
Run nothing else at the same time.
"""
import argparse
import json
import math
import os
import statistics
import subprocess

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('programs')
p.add_argument('out')
p.add_argument('engines', nargs='+')
p.add_argument('--cpus', default='15-19')
p.add_argument('--rounds', type=int, default=3)
p.add_argument('--only', default='')
a = p.parse_args()
engines = [e.split('=', 1) for e in a.engines]
names = a.only.split(',') if a.only else sorted(f[:-3] for f in os.listdir(a.programs) if f.endswith('.js'))
times = {n: {e: [] for e, _ in engines} for n in names}


def run(engine, binary, name):
    program = os.path.join(a.programs, name + '.js')
    command = [binary, os.path.join(a.programs, 'launch.cjs'), program, name] if not engine.startswith('libscript') else [binary, program]
    try:
        out = subprocess.run(['taskset', '-c', a.cpus] + command, capture_output=True, text=True, timeout=120).stdout
    except subprocess.TimeoutExpired:
        return None
    line = next((l for l in out.splitlines() if l.startswith('RESULT')), None)
    return [float(x) for x in line.split('\t')[2].split()] if line else None


for r in range(a.rounds):
    turn = engines[r % len(engines):] + engines[:r % len(engines)]
    for n in names:
        for e, binary in turn:
            t = run(e, binary, n)
            if t:
                times[n][e].append(t)
    json.dump(times, open(a.out, 'w'))

parts = (('first', lambda t: t[0]), ('later', lambda t: statistics.median(t[len(t) // 2:])), ('whole', sum))
base = engines[-1][0]
done = [n for n in names if all(times[n][e] for e, _ in engines)]
best = lambda n, e, part: min(part(t) for t in times[n][e])
for e, _ in engines[:-1]:
    print(f'{e} / {base}, {len(done)} programs')
    for n in sorted(done, key=lambda n: -best(n, e, parts[1][1]) / best(n, base, parts[1][1])):
        print(f'  {n:32}' + ' '.join(f'{k} {best(n, e, f) / best(n, base, f):6.2f}' for k, f in parts))
    print('  geometric mean                  ' + ' '.join(
        f'{k} {math.exp(statistics.mean(math.log(best(n, e, f) / best(n, base, f)) for n in done)):6.2f}' for k, f in parts))
print('no result:', ', '.join(n for n in names if n not in done) or 'none')
