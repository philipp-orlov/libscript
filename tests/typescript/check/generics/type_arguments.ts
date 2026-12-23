interface A<T> { t: T }
interface B<T, U = T[]> { t: T; u: U }
let a1: A;
let a2: A<number, string>;
let b1: B;
let b2: B<number> = { t: 1, u: ["s"] };
let b3: B<number, string, boolean>;
interface C<T = string, U> {}
type D<T = U, U = string> = T;
interface N { x: 1 }
let n: N<string>;
type E<T, T> = T;
class F<T> { static x: T; static m(): T { throw 1; } }
new F<string, number>();
new F<string>();
let p: Promise;
let arr: Array;
let m: Map<string>;
function g<T>() { let x: T<string>; }
g<string>();
g<string, string>();
type Self<T> = T extends string ? Self : never;
