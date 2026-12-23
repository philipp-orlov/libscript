namespace I1 {
interface S<T> { <U>(x: U, t: T): [T, U];
}
declare let s1: S<string>;
declare let s2: S<number>;
s1 = s2;
}
namespace I2 {
interface S<T> { v(a: T): void;
w: (a: T) => T;
<U>(x: U, t: T): [T, U];
<U>(x: U, t: T, z: 1): [T, U, 1];
}
declare let s1: S<string>;
declare let s2: S<number>;
s1 = s2;
}
namespace I3 {
interface S<T> { m<U>(x: U, t: T): [T, U];
f: (a: T) => T }
declare let s1: S<string>;
declare let s2: S<number>;
s1 = s2;
}
namespace I4 {
class A<T> { static make<U>(x: U) { return new A<U>();
} p!: <U>(x: U, t: T) => [T, U];
q!: (t: T) => T }
declare let s1: A<string>;
declare let s2: A<number>;
s1 = s2;
}
namespace I5 {
interface S<T extends unknown = any> { <U extends T>(x: U): U;
<U extends T>(x: U, y: T): T;
a: (t: T) => T }
declare let s1: S<string>;
declare let s2: S<number>;
declare let s3: S<unknown>;
declare let s4: S;
s1 = s2;
s1 = s3;
s3 = s1;
s1 = s4;
s4 = s1;
}
namespace I6 {
interface S<T> { new (t: T): S<T>;
(t: T): T }
declare let s1: S<string>;
declare let s2: S<string | number>;
s1 = s2;
s2 = s1;
const x: PromiseConstructor = s1;
const y: S<1> = Promise;
}
namespace S1 {
interface S<T> { <U>(x: U): [T, U]; new <V>(v: T): T }
declare let s1: S<string>; declare let s2: S<number>;
s1 = s2;
}
