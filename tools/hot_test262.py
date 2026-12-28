#!/usr/bin/env python3
"""Run each test of test262 many times in one realm, compiled at once, and compare with the interpreter.

usage: hot_test262.py <out.jsonl> [path-prefix ...]
LS is an engine built with SCRIPT_JIT_ENV_OVERRIDE, T262 the folder of test262. ROUNDS (30), T262_JOBS (16), T1 (2) and T2 (8)
set the rounds, the programs at a time, and the calls after which the baseline tier and the optimizing tier compile.
A test becomes the body of a function. Many tests cannot pass twice in one realm, so what counts is a difference: the JSON lines
name each test whose rounds end in another way than with SCRIPT_JIT=off. Tests of modules, async tests, raw tests, negative tests
and those that import are left out.
"""
import json, os, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

import run_test262 as one

ROUNDS = int(os.environ.get('ROUNDS', '30'))
HOT = dict(os.environ, SCRIPT_JIT='tiered:' + os.environ.get('T1', '2'), SCRIPT_VM_TIER2=os.environ.get('T2', '8'), GRAPH_SYNC='1')
COLD = dict(os.environ, SCRIPT_JIT='off')
LOOP = """
var __ends = {};
function __test() {%s
}
for (let __i = 0; __i < %d; ++__i) {
    let end;
    try { __test(); end = "ok"; } catch (e) { try { end = e.name + ":" + String(e.message).slice(0, 80); } catch (f) { end = "odd"; } }
    __ends[end] = (__ends[end] || 0) + 1;
}
print(JSON.stringify(__ends));
"""

def ends(program, env, folder):
    try:
        p = subprocess.run([one.LIBSCRIPT, '--test262', program], capture_output=True, timeout=40, env=env, cwd=folder)
    except subprocess.TimeoutExpired:
        return 'timeout'
    if p.returncode:
        return 'exit %d %s' % (p.returncode, p.stderr.decode('utf-8', 'replace')[:150])
    return p.stdout.decode('utf-8', 'replace').strip().split('\n')[-1]

def run(path, folder):
    """None for a test that is left out, else (name, hot, cold); hot is None when all rounds pass."""
    with open(path, encoding='utf-8', errors='surrogateescape', newline='') as f:
        src = f.read()
    meta = one.parse_meta(src)
    flags = set(meta.get('flags', []))
    if flags & {'raw', 'module', 'async', 'CanBlockIsFalse'} or meta.get('negative') or 'import(' in src or 'import.' in src:
        return None
    name = str(path.relative_to(one.T262))
    parts = ['"use strict";\n' if 'onlyStrict' in flags else '', one.SHIM_LS]
    parts += [one.harness(i) for i in ['assert.js', 'sta.js'] + meta.get('includes', [])]
    program = os.path.join(folder, name.replace('/', '_'))
    with open(program, 'w', encoding='utf-8', errors='surrogateescape', newline='') as f:
        f.write(''.join(parts) + LOOP.replace('%d', str(ROUNDS)).replace('%s', src, 1))
    hot = ends(program, HOT, folder)
    cold = None if hot == '{"ok":%d}' % ROUNDS else ends(program, COLD, folder)
    os.unlink(program)
    return (name, None, None) if cold is None or hot == cold else (name, hot[:200], cold[:200])

def main():
    files = [x for pre in sys.argv[2:] or ['test/built-ins', 'test/language', 'test/annexB', 'test/staging']
             for x in sorted((one.T262 / pre).rglob('*.js')) if '_FIXTURE' not in x.name and not x.name.startswith('__t262_')]
    print(len(files), 'tests', flush=True)
    began, left, differ = time.time(), 0, 0
    with tempfile.TemporaryDirectory(prefix='hot262-') as folder, open(sys.argv[1], 'w') as out, \
            ThreadPoolExecutor(int(os.environ.get('T262_JOBS', '16'))) as pool:
        for r in pool.map(lambda p: run(p, folder), files):
            left += r is None
            if r and r[1] is not None:
                differ += 1
                out.write(json.dumps(r) + '\n')
                out.flush()
    print('done', len(files), 'left out', left, 'differ', differ, 'in', round(time.time() - began), 's', flush=True)

if __name__ == '__main__':
    main()
