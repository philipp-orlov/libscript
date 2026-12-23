type A = readonly string;
type B = readonly string[];
type C = unique symbol;
let c: unique symbol = Symbol();
const c2: unique symbol = Symbol();
function f(x: any): asserts y {}
function g(x: any): z is string { return true; }
type G = [a: string, number];
type H = [a?: string, b: string];
type I = [...string[], ...number[]];
type K = [string?, number];
type L = [...string[], number?];
type M = infer U;
type N = [...rest: string[]];
type O = [...rest?: string[]];
type P = [...string];
type Q = readonly readonly string[];
type R = readonly Array<string>;
