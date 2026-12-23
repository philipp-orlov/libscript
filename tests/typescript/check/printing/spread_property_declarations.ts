// @strict: true
type Opt = { a?: boolean };
interface Conf { v?: Opt; n: number }
declare const v: Opt | undefined;
declare const o: Partial<Conf> | undefined;
let q: { x: 1 } = { ...o, v, n: 1, ...o };
q = { v, ...o };
let y = { v, ...o };
q = y;
