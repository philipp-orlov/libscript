function a() { return b(); }
function b() { return a(); }
const c = () => c();
const d = { m() { return d.m(); } };
class E { x = this.y; y = this.x; f() { return this.g(); } g() { return this.f(); } }
let h = h + 1;
const i = i.x;
const [j] = [j];
function k(n: number) { return n ? k(n - 1) : 1; }
k(1).foo;
const l = (n: number) => n ? l(n - 1) : 1;
var m = () => m;
