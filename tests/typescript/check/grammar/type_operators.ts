type A = readonly string;
type B = readonly string[];
type C = unique symbol;
type D = keyof;
type E = typeof 1;
type F = asserts x;
function f(x: any): asserts y {}
function g(x: any): z is string { return true; }
type G = [a: string, number];
type H = [a?: string, b: string];
type I = [...string[], ...number[]];
type J = [...a: string[]];
type K = [string?, number];
type L = [...string[], number?];
type M = infer U;
