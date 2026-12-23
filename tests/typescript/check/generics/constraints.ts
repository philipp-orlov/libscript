function len<T extends { length: number }>(x: T): number { return x.length + x.size; }
len("a"); len([1]); len(1); len({ length: "1" });
function get<T, K extends keyof T>(t: T, k: K): T[K] { return t[k]; }
get({ a: 1, b: "s" }, "c");
const n: number = get({ a: 1, b: "s" }, "b");
class Box<T extends string> { constructor(public v: T) {} }
new Box(1);
let b: Box<number>;
interface C<T extends U, U> { t: T; u: U }
let c: C<string, number>;
type Rec<T extends Rec<T>> = { self: T };
type Circ<T extends T> = T;
type Circ2<T extends U, U extends T> = T;
function merge<A extends object, B extends object>(a: A, b: B): A & B { return { ...a, ...b }; }
merge({ a: 1 }, 2);
merge({ a: 1 }, { b: 2 }).c;
function assign<T extends { a: number }>(t: T): T { return { a: 1 }; }
function cmp<T extends number | string>(a: T, b: T) { return a < b || a === "x"; }
