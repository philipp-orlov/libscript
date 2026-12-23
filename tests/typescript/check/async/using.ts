// @target: es2022
// @lib: esnext,dom
class R { [Symbol.dispose]() {} v = 1 } class AR { async [Symbol.asyncDispose]() {} v = "s" }
{ using r = new R(); r.v.foo; r = new R(); }
{ using a = 1; using b = { x: 1 }; using c = null; using d = undefined; using e = new AR(); }
{ await using a = new AR(); await using b = new R(); await using c = 1; a.v.foo; }
function f() { await using x = new AR(); }
async function g() { await using x = new AR(); using y = Math.random() > 0.5 ? new R() : null; y.v; y?.v; }
for (using x of [new R()]) x.v.foo; for (using x of [1]) {} for (using x = new R(); ;) { break; } for (using x in {}) {}
{ using { v } = new R(); using [q] = []; } { using z; } using top = new R();
export using ex = new R();
switch (1) { case 1: using s = new R(); }
const stack = new DisposableStack();
stack.use(new R()).v.foo;
stack.use(1);
stack.defer(1);
if (true) using w = new R();
declare using dd: R;
const using = 1;
using.foo;
