let a = null;
a = 1;
a.foo;
let b = undefined;
b = "x";
b.foo;
const c = null;
c.foo;
const d = [null, undefined];
d.push(1);
const e = { x: null, y: undefined };
e.x = 1;
e.y = 2;
function f() { return null; }
f().x;
function g(x = null, y = undefined) { x = 1; y = 1; }
g(1, 2);
let h;
h = null;
h.x;
class A { x = null; y; constructor() { this.y = undefined; this.x = 1; } }
