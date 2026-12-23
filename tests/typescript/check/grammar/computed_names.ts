declare const s: string;
const u = Symbol();
interface A { [s]: number; [u]: number; ["lit"]: string; [1 + 2]: boolean; }
class B {
  [s] = 1;
  [u] = 2;
  [s + "x"]() {}
  ["m"]() {}
}
type C = { [s]: 1; [u]: 1 };
enum D { [s] = 1, ["ok"] = 2, [`t`] = 3 }
declare class E { [s]: number }
const o = { [s]: 1, [u]: 2, [{}]: 3, [null!]: 4 };
o[u].toFixed();
o["whatever"];
new B()[u].toFixed();
new B()["nothing"];
