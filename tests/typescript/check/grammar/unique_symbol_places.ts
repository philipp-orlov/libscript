declare const a: unique symbol;
declare let b: unique symbol;
let c: unique symbol = Symbol();
const d: unique symbol = Symbol();
class A { static readonly x: unique symbol; static y: unique symbol; readonly z: unique symbol; }
interface I { readonly x: unique symbol; y: unique symbol; }
type T = unique symbol; type V = { readonly x: unique symbol };
function f(x: unique symbol): unique symbol { return x; }
const { e }: { e: unique symbol } = null!;
