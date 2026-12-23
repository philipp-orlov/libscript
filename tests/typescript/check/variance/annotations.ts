interface Co<out T> { get(): T }
interface Contra<in T> { set: (x: T) => void }
interface Inv<in out T> { x: T }
interface BadCo<out T> { set: (x: T) => void }
interface BadContra<in T> { get(): T }
type AliasBad<in T> = { get: () => T };
type Prim<out T> = T;
type Un<out T> = string;
class K<out T> { private v!: T; set = (x: T) => {}; }
function f<in T>(x: T) {}
interface Dup<in in T> {} interface Order<out in T> {}
declare let a: Inv<string | number>, b: Inv<string>;
a = b; b = a;
declare let c: Co<string | number>, d: Co<string>; c = d; d = c;
declare let e: Contra<string | number>, g: Contra<string>; e = g; g = e;
class M<in T> { m(x: T) {} }
