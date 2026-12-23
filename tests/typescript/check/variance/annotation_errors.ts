type A<in T> = { v: T };
type B<out T> = { f: (x: T) => void };
type C<in out T> = { v: T };
type D<out T> = { v: T };
type E<in T> = (x: T) => void;
declare let a: C<string>;
declare let b: C<string | number>;
a = b;
b = a;
declare let c: D<string>;
declare let d: D<string | number>;
d = c;
c = d;
declare let e: E<string>;
declare let f: E<string | number>;
e = f;
f = e;
interface I<out T> { m(x: T): void; p: T }
interface J<in T> { get(): T }
class K<out T> { x!: T; f!: (x: T) => T; }
type L<in T> = T;
type M<out T> = T extends string ? 1 : 2;
function n<in T>(x: T) { }
interface O<out out T> { }
interface P<out in T> { }
type Q<const T> = T;
class R<const out T> { }
