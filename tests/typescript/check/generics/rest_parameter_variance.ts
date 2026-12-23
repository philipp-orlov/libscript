// @strict: true
interface ZT<O = unknown, I = unknown> { o: O; i: I }
type FIn = ZT<unknown[], unknown[]>;
interface Tup extends ZT<any[] | [], any[] | []> { t: 1 }
type I1<A extends FIn> = (...args: FIn extends A ? never[] : A["o"]) => void;
declare let a: I1<FIn>; declare let b: I1<ZT<[1], [1]>>; declare let c: I1<Tup>; declare let d: I1<any>;
a = b; b = a; a = c; c = a; b = c; c = b; d = a; a = d; b = d; d = b; c = d; d = c;
