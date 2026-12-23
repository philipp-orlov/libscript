a: for (;;) { a: for (;;) { break a; } }
b: { break b; continue b; }
c: for (;;) { continue c; }
c: for (;;) { (() => { break c; })(); }
break d;
d: function f() { }
d: const x = 1;
e: e: 1;
if (true) f: function g() { }
