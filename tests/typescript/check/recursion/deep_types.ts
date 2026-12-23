interface List<T> { value: T; next: List<T> | null }
declare let a: List<string>;
declare let b: List<number>;
a = b;
interface Tree<T> { v: T; kids: Tree<T>[] }
interface Tree2<T> { v: T; kids: Tree2<T>[] }
declare let t1: Tree<number>;
declare let t2: Tree2<number>;
t1 = t2;
declare let t3: Tree2<string>;
t1 = t3;
interface Expand<T> { v: T; n: Expand<T[]> }
interface Expand2<T> { v: T; n: Expand2<T[]> }
declare let e1: Expand<number>;
declare let e2: Expand2<number>;
e1 = e2;
declare let e3: Expand2<string>;
e1 = e3;
interface A { x: B } interface B { x: A; y?: string }
interface C { x: D } interface D { x: C; y?: number }
declare let c: C; const z: A = c;
