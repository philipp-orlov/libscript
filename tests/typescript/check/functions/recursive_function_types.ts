const top = () => top;
top.foo;
export const typed = (n: number) => n > 0 ? typed : 1;
const inObject = { f: () => inObject };
inObject.foo;
let once: null = top;
namespace N { export const inner = () => inner; inner.foo; }
function named() { return named; }
named.foo;
function outer() {
  const local = () => local;
  local.foo;
  function nested() { return nested; }
  nested.foo;
}
const wrapped = (() => wrapped);
class C { static make() { return C.make; } field = () => this.field; }
C.make.foo;
