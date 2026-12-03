#!/usr/bin/env python3
"""sstep.py: reports from the pc list that sstep writes. Run the program with T2MAP=FILE and SCRIPT_VM_CODEDUMP=DIR.

  sstep.py rows T2MAP PCS [TOP]           per bytecode of SSA code: share, executions, instructions for each execution
  sstep.py code BIN BASE PCS LO HI [MIN]  the code of one function (a t2-*.bin of the code dump, BASE its address in
                                          hex from T2MAP), bytes LO to HI, with the executions of each instruction
  sstep.py mix BIN BASE PCS               the kinds of the instructions that ran in one function, and the pairs
"""
import bisect, collections, re, subprocess, sys


def disasm(path, lo=None, hi=None):
    cmd = ['objdump', '-D', '-b', 'binary', '-m', 'aarch64']
    if lo is not None:
        cmd += ['--start-address=%d' % lo, '--stop-address=%d' % hi]
    out = subprocess.run(cmd + [path], capture_output=True, text=True).stdout
    for line in out.split('\n'):
        m = re.match(r'\s*([0-9a-f]+):\s+[0-9a-f]+\s+(\S+)\s*(.*)', line)
        if m:
            yield int(m.group(1), 16), m.group(2), m.group(3).split('//')[0].strip()


def rows(t2map, pcs, top=25):
    table = []
    for line in open(t2map):
        p = line.split()
        if len(p) >= 6:
            table.append((int(p[0], 16) + int(p[4]), p[1], p[3], int(p[5]), int(p[0], 16), p[6] if len(p) > 6 else ''))
    table.sort()
    addrs = [r[0] for r in table]
    count, entered = collections.Counter(), collections.Counter()
    total = inside = 0
    prev = None
    for line in open(pcs):
        ip = int(line, 16)
        total += 1
        k = bisect.bisect_right(addrs, ip) - 1
        # (Code after a function's last row is another function's, or baseline code: not counted.)
        if k < 0 or ip < table[k][4] or ip - table[k][0] > 60000:
            prev = None
            continue
        inside += 1
        count[k] += 1
        if k != prev and ip == table[k][0]:
            entered[k] += 1
        prev = k
    print('%d instructions, %.1f%% in SSA code' % (total, 100.0 * inside / total))
    by_op, by_entry = collections.Counter(), collections.Counter()
    for k, n in count.items():
        name = table[k][2] + ' ' + table[k][5]
        by_op[name] += n
        by_entry[name] += entered[k]
    print(' | '.join('%s %.1f%% (%.0f)' % (o, 100.0 * n / total, n / max(1, by_entry[o])) for o, n in by_op.most_common(14)))
    for k, n in count.most_common(top):
        r = table[k]
        print('%5.2f%% %7d x %6.1f  %s %s@%d %s' % (100.0 * n / total, entered[k], n / max(1, entered[k]), r[1], r[2], r[3], r[5]))


def code(path, base, pcs, lo, hi, least=0.0):
    count = collections.Counter()
    for line in open(pcs):
        ip = int(line, 16) - base
        if 0 <= ip < (1 << 22):
            count[ip] += 1
    for at, op, args in disasm(path, lo, hi):
        if count[at] >= least:
            print('%8d %5x: %s %s' % (count[at], at, op, args))


def mix(path, base, pcs):
    ins = {at: (op, args) for at, op, args in disasm(path)}
    kinds, pairs = collections.Counter(), collections.Counter()
    inside = 0
    prev = None
    for line in open(pcs):
        ip = int(line, 16) - base
        if ip not in ins:
            prev = None
            continue
        inside += 1
        op, args = ins[ip]
        kind = op
        if op == 'mov':
            kind = 'mov #' if '#' in args else 'mov reg'
        elif op in ('ldr', 'str') and '[' not in args:
            kind = op + ' literal'
        elif op in ('ldr', 'str'):
            kind = op + (' frame' if '[x28' in args else ' registers' if '[x19' in args else ' vm' if '[x21' in args else '')
        kinds[kind] += 1
        if prev and prev[0] + 4 == ip:
            pairs[(prev[1], kind)] += 1
        prev = (ip, kind)
    print('%d instructions' % inside)
    print(' | '.join('%s %.1f%%' % (k, 100.0 * n / inside) for k, n in kinds.most_common(28)))
    print(' | '.join('%s, %s %.1f%%' % (a, b, 100.0 * n / inside) for (a, b), n in pairs.most_common(24)))


if __name__ == '__main__':
    a = sys.argv
    if len(a) >= 4 and a[1] == 'rows':
        rows(a[2], a[3], int(a[4]) if len(a) > 4 else 25)
    elif len(a) >= 7 and a[1] == 'code':
        code(a[2], int(a[3], 16), a[4], int(a[5]), int(a[6]), float(a[7]) if len(a) > 7 else 0.0)
    elif len(a) == 5 and a[1] == 'mix':
        mix(a[2], int(a[3], 16), a[4])
    else:
        sys.exit(__doc__)
