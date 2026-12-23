declare let a: Array<string>;
declare let b: Array<string | number>;
b = a;
a = b;
declare let c: ReadonlyArray<string>;
c = b;
declare let d: Set<string>;
declare let e: Set<string | number>;
d = e;
e = d;
declare let f: Promise<string>;
declare let g: Promise<string | number>;
f = g;
g = f;
declare let h: Map<string, 1>;
declare let i: Map<string | number, 1>;
h = i;
i = h;
class Box<T> { constructor(private v: T) { } get() { return this.v; } }
let j = new Box("a");
let k = new Box(1);
j = k;
k = new Box<number | string>(1);
let l: Box<unknown> = k;
class Sink<T> { put = (x: T) => { }; }
let m = new Sink<string>();
let n = new Sink<string | number>();
m = n;
n = m;
class Both<T> { f = (x: T): T => x; }
let o = new Both<string>();
let p = new Both<string | number>();
o = p;
p = o;
class Phantom<T> { }
let q = new Phantom<string>();
let r = new Phantom<number>();
q = r;
class Meth<T> { put(x: T) { } }
let s = new Meth<string>();
let t = new Meth<string | number>();
s = t;
t = s;
t = new Meth<boolean>();
