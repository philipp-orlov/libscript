// @allowUnusedLabels: false
// @allowUnreachableCode: false
let x: string | number = 1;
outer: for (;;) { for (;;) { x = "a"; break outer; } }
x.foo;
unused: for (;;) { break; }
do { x = 1; if (Math.random()) continue; x = "b"; } while (x.foo);
while (x === 1) { x.foo; x = "c"; }
for (x = 1; x < 3; x++) x.foo;
x.foo;
for (;;) { }
x = 1;
function f(n: { next?: typeof n; v: 1 } | undefined) { while (n) { n.v.foo; n = n.next; } n.foo; }
function g(xs: (string | null)[]) { let last: string | null = null; for (const s of xs) { if (s) last = s; } last.length; last?.foo; }
function h() { let r = null; for (let i = 0; i < 3; i++) r = i; return r.foo; }
