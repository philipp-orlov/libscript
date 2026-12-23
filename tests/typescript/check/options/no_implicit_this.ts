function f() { this.x; }
const o = { a: 1, f() { this.a.foo; this.b; const g = function () { this.c; }; const h = () => this.a.foo; }, get g() { return this.a; }, p: function () { return this.a.foo; }, n: { m() { this.a; } } };
class C { x = 1; m() { function i() { this.x; } const j = function () { return this; }; } static s() { this.y; } }
const arrow = () => this;
interface T { x: number }
declare function withThis(o: { f(): void } & ThisType<{ zz: number }>): void;
withThis({ f() { this.zz.foo; this.f; } });
[1].forEach(function () { this.x; }, { x: 1 });
document.addEventListener("click", function () { this.body.foo; });
function k(this) {}
export {};
this.foo;
