interface Opts { a?: number; b?: string }
const x1 = { c: 1 };
const o1: Opts = x1;
const o2: Opts = {};
const o3: Opts = "s";
const o4: Opts = 1;
const o5: Opts = () => 1;
const o6: Opts = { a: 1, ...x1 };
class K { a = 1; z = 2 }
const o7: Opts = new K();
class L { z = 2 }
const o8: Opts = new L();
declare function f(o: Opts): void;
f(L);
f([1]);
declare function getOpts(): Opts;
f(getOpts);
const o9: Opts | number = "x";
const o10: Partial<K> & { q?: 1 } = new L();
