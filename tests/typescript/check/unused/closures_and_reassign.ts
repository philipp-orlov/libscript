// @noUnusedLocals: true
// @noUnusedParameters: true
export {};
let a = 1;
a = 2;
let b = 1;
b++;
let c = 1;
c += b;
const d = () => d();
function e() { e(); }
class F { static make() { return new F(); } }
type G = { g: G };
interface H { h: H }
const i = 1, j = 2;
console.log(j);
for (const k of [1]) { }
for (const _k of [1]) { }
for (let l = 0; ;) { break; }
try { } catch (m) { }
const { n, ...o } = { n: 1, p: 2 };
console.log(o);
const { q, r } = { q: 1, r: 2 };
const [s, t] = [1, 2];
console.log(t);
export function u(v: number, _w: number, { x, y }: { x: 1; y: 2 }, [z]: number[]) { return y; }
