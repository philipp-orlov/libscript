// @target: esnext
export { };
class D { [Symbol.dispose]() { } v = 1; }
class AD { async [Symbol.asyncDispose]() { } w = 1; }
class N { } using a = new D();
a.v.foo;
a = new D();
using b = new N();
using c = null;
using d = undefined;
using e = new AD();
await using f = new AD();
f.w.foo;
await using g = new D();
await using h = new N();
using i = { [Symbol.dispose]: 1 };
using j = Math.random() ? new D() : null;
j.v;
using { v } = new D();
using k;
using [l] = [];
for (using m of [new D()]) m.v.foo;
for (await using n of [new AD()]) n.w.foo;
for (using o in {}) { } using q = new D(), r = new N();
function s() { await using t = new AD(); using x = new D(); return x; }
class Stk { #s = new DisposableStack(); x() { this.#s.use(new D()).v.foo; this.#s.use(1); this.#s.adopt(1, y => y.foo); this.#s.defer(1); } }
export using z = new D();
declare using aa: D;
switch (1) { case 1: using bb = new D(); }
if (true) using = 1;
var using;
using = 2;
using.foo;
