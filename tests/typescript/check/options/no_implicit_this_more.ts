function a() { return this.x; }
function b(this: { x: 1 }) { this.x.foo; a.call(this); }
const c = { v: 1, f() { return this.v.foo; }, g: function () { return function () { return this; }; }, h: () => this };
class K { v = 1; f() { return function () { return this.v; }; } g() { return () => this.v.foo; } static s = this.name; } b();
c.f();
const d = b.bind({ x: 1 });
d();
const e: { f(this: { q: 1 }): void } = { f() { this.q.foo; } };
e.f();
this.foo;
function g(cb: (this: Date) => void) { } g(function () { this.foo; });
g(() => this);
setTimeout(function () { this.x; });
namespace N { this.x; }
enum E { a = this.x }
function h(a = this.y) { } [1].map(function () { return this; }, { t: 1 });
