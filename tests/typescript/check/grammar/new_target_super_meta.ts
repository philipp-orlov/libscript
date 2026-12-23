// @module: commonjs
new.target;
function f() { return new.target; }
const a = () => new.target;
class A {
  x = new.target;
  constructor() { super(); new.target.name; }
}
super.x;
function g() { super(); }
class B extends A {
  m() { super(); super.m2(); }
  static s = super.name;
  constructor() { const f = () => super(); f(); }
}
const o = { m() { super.toString(); }, p: () => super.toString(), q: function () { super.x; } };
import.meta;
new.foo;
