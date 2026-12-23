// @noUnusedLocals: true
export {};
const x = 1;
let y = 2; y = 3;
function f() { const inner = 1; let z; z = 1; return function g() {}; }
class C { private p = 1; private m() {} #h = 2; private used = 1; get() { return this.used; } private static s = 1; private set w(v: number) {} private get r() { return 1; } constructor(private q: number, private readonly r2: string) {} }
interface I {} type A = 1; enum E { A } namespace N { const hidden = 1; export const shown = 2; }
const { d, e, ...rest } = { d: 1, e: 2, g: 3 };
const [h, , i] = [1, 2, 3];
const { j: { k } } = { j: { k: 1 } };
const { only } = { only: 1 };
for (const l of [1]) {} for (const m in {}) {} for (let n = 0; ; ) { break; } try {} catch (err) {}
const _ignored = 1; const [_o, o2] = [1, 2]; o2; const { p: _p, q } = { p: 1, q: 2 }; q;
function rec() { rec(); } function gen<T1, T2>(x: T1) { return x; } gen(1); type Un<X, Y> = X; let un: Un<1, 2>; un!;
type Inf<T> = T extends (infer Q)[] ? 1 : 2; type Mp = { [K in "a"]: 1 }; let mp: Mp; let inf: Inf<1>; mp!; inf!;
let onlyWritten = 0;
onlyWritten++;
let compound = 1;
compound += 1;
const obj = { x };
const fnExpr = function named() {};
fnExpr();
