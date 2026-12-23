// @lib: es2022
class R { v = 1 } { using r = new R(); r.v.foo; } async function f() { await using r = new R(); }
