#!/bin/sh
# run.sh BIN_A BIN_B [ROUNDS]: the micro suite on two binaries, interleaved; best per case; ratio B/A and the geometric mean.
# A binary may be `node` or `bun` too. Time on a quiet machine.
A=$1; B=$2; N=${3:-3}; D=$(dirname "$0"); T=${TMPDIR:-/tmp}/micro.$$; mkdir -p $T
i=0; while [ $i -lt $N ]; do "$A" $D/suite.js > $T/a$i 2>&1; "$B" $D/suite.js > $T/b$i 2>&1; i=$((i+1)); done
python3 - $T $N <<'P'
import sys, math
d, n = sys.argv[1], int(sys.argv[2])
def best(p):
    r = {}
    for i in range(n):
        for l in open('%s/%s%d' % (d, p, i)):
            f = l.split()
            if len(f) == 2:
                try: v = float(f[1])
                except ValueError: continue
                r[f[0]] = min(v, r.get(f[0], v))
    return r
a, b = best('a'), best('b'); logs = []
print('%-24s %10s %10s %7s' % ('case', 'A', 'B', 'B/A'))
for k in a:
    if k in b and a[k] > 0 and b[k] > 0:
        logs.append(math.log(b[k] / a[k])); print('%-24s %10.2f %10.2f %7.2f' % (k, a[k], b[k], b[k] / a[k]))
print('geomean B/A %.3f over %d cases' % (math.exp(sum(logs) / len(logs)), len(logs)))
P
rm -rf $T
