interface Out<out T> { get(): T }
interface In<in T> { set: (x: T) => void }
interface Both<in out T> { v: T }
interface Bad<out T> { set: (x: T) => void }
interface Bad2<in T> { get(): T }
declare let o1: Out<string>; declare let o2: Out<string | number>;
o2 = o1;
o1 = o2;
declare let i1: In<string>; declare let i2: In<string | number>;
i1 = i2;
i2 = i1;
declare let b1: Both<string>; declare let b2: Both<string | number>;
b1 = b2;
b2 = b1;
type A<in T> = { f(x: T): void };
type B<out T> = T;
function f<in T>() { }
class C<out T> { constructor(private x: T) { } set(x: T) { this.x = x; } }
class D<out T> { v?: T; w: (x: T) => void = () => { }; }
