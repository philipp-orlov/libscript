type A = B; type B = A;
type C = { x: C };
type D = D[];
type E = [E] | 1;
interface F extends F {}
interface G extends H {} interface H extends G {}
class I extends I {}
class J extends K {} class K extends J {}
type L = typeof l; declare const l: L;
const m = { a: m };
const n = () => n();
type O = O | O;
type P = keyof P;
type Q = Q["a"];
let r = s; let s = r;
function t() { return u(); } function u() { return t(); }
class V { x = this.y; y = this.x; }
enum W { a = b, b = a }
type X<T> = X<T>;
interface Y extends Array<Y> {}
