export {};
declare global {
  interface Array<T> { last(): T | undefined; }
  interface Window { app: { v: number } }
  var myGlobal: string;
  function gf(x: number): void;
  interface String { shout(): number }
  const dup: 1; const dup: 2;
}
[1].last()?.toFixed();
["a"].last().length;
"a".shout().foo;
window.app.v.foo;
myGlobal.foo;
gf("s");
globalThis.myGlobal.foo;
globalThis.nothing;
window.myGlobal;
Array.prototype.last = function () { return this[this.length - 1]; };
Array.prototype.last = 1;
namespace X { declare global {} }
