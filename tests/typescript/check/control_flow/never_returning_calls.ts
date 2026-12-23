declare function fail(m: string): never;
declare const o: { fail(): never; f: () => never };
declare const proc: { exit(n: number): never };
function a(x: string | null) { if (!x) fail("x"); x.foo; }
function b(x: string | null) { if (!x) o.fail(); x.foo; }
function c(x: string | null) { if (!x) proc.exit(1); x.foo; }
function d(x: string | null): number { if (x) return 1; fail("x"); }
function e(x: string | null): number { if (x) return 1; o.f(); }
const fail2 = () => { throw 1; }; function f(x: string | null) { if (!x) fail2(); x.foo; }
function g(x: string | null) { x ?? fail("a"); x.foo; }
function h(x: string | null) { const y = x ?? fail("a"); y.foo; }
function i(x: string | null) { x || fail("a"); x.length; }
