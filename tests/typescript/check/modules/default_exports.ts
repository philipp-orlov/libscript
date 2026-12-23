// @filename: fn.ts
export default function (x: string) { return x.length; }
// @filename: cls.ts
export default class { a = 1; }
// @filename: expr.ts
export default { a: 1, b: "x" };
// @filename: iface.ts
export default interface I { a: 1 }
// @filename: none.ts
export const x = 1;
// @filename: two.ts
export default 1; export default 2; const a = 1; export { a as default };
// @filename: main.ts
import f from "./fn";
import C from "./cls";
import o from "./expr";
import I from "./iface";
import n from "./none";
import { default as g, x } from "./fn";
import * as ns from "./cls";
f(1).foo; new C().a.foo; o.a.foo; o.c; const i: I = { a: 2 }; I; n; g("a").foo; new ns.default().a.foo; ns(); new ns();
