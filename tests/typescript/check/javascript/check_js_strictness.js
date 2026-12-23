// @checkJs: true
// @strict: false
function f(a, b) { return a.x + b; } f();
f(1);
f(1, 2, 3);
let n = null;
n = 1;
n = "a";
const o = { a: 1 };
o.b = 2;
o.c;
let u;
u.foo;
[].concat(1);
var e = [];
e.push("a");
e[0].foo;
"a" * 2;
1 + {};
null.x;
undefined.x;
if (o = 1) { }
const c = 1;
c = 2;
x = 1;
x.foo;
this.y = 1;
y;
f.z = 1;
f.z.foo;
f.w;
new Date().foo;
parseInt(1);
document.foo;
module.exports;
require("x");
process.argv;
class A { m() { return this.q; } }
new A().m().foo;
new A().r = 1;
switch (1) { case "a": } return1;
"a".foo;
JSON.parse(1).foo;
Math.max("1");
setTimeout("a", "b");
for (var i in 1) { } delete c;
with (o) { }
