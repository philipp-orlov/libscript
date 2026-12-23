const a = (1, "x");
a.foo;
const b = (f(), 2);
b.foo;
function f() { return 1; }
const c = void 0;
c.foo;
const o: { a?: 1; b: 2; readonly c?: 3 } = { b: 2 };
delete o.a;
delete o.b;
delete o.c;
delete o;
delete f().x;
delete 1;
const d: string = delete o.a;
const e: number = void f();
const g = typeof 1;
g.foo;
const h: "number" = typeof 1;
const i: string = typeof 1;
if (typeof 1 === "nubmer") { }
const j = !1;
j.foo;
const k: true = !0;
const l = -"1";
l.foo;
const m = +{};
~"x";
-Symbol();
