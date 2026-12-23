type Fn<A, R> = (a: A) => R;
declare let f1: Fn<string, number>, f2: Fn<string | number, 1>, f3: Fn<string, string>;
f1 = f2; f2 = f1; f1 = f3;
type Pair<T> = { a: T; b: T[] };
declare let p1: Pair<string>, p2: Pair<number>, p3: Pair<string | number>;
p1 = p2; p3 = p1; p1 = p3;
type Cond<T> = { v: T extends string ? 1 : 2 };
declare let c1: Cond<string>, c2: Cond<number>;
c1 = c2;
type Key<T> = { k: keyof T };
declare let k1: Key<{ a: 1; b: 2 }>, k2: Key<{ a: 1 }>;
k1 = k2; k2 = k1;
class Box<T> { constructor(public v: T) {} map<U>(f: (x: T) => U): Box<U> { return new Box(f(this.v)); } }
declare let b1: Box<{ x: { y: string } }>, b2: Box<{ x: { y: number } }>;
b1 = b2;
type Rec<T> = { v: T; r?: Rec<T> };
declare let r1: Rec<string>, r2: Rec<number>; r1 = r2;
function g<T extends string>(x: Box<T>, y: Box<string>) { y = x; x = y; }
