function f() { }
f.a = 1;
f.b = (x: string) => x;
f.a.foo;
f.b(1);
f.c;
const g = () => 1;
g.x = "a";
g.x.foo;
g.x = 2;
const h: () => void = () => { };
h.x = 1;
let i = () => { };
i.x = 1;
f.name = "x";
f.length.foo;
f.call;
class A { static m() { } }
A.y = 1;
A.m.z = 1;
