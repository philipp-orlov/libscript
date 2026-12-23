// @filename: a.ts
const a = 1, b = 2;
export { a, b as default };
export { a };
export { nope };
export { a as c, b as c };
export default 1;
export { type T, T as T2 }; type T = 1; export let d; export const { e, f: [g] } = { e: 1, f: ["s"] }; export { Array };
// @filename: b.ts
export * from "./a";
export { a as aa, zz } from "./a";
export * as ns from "./a";
export type { T } from "./a";
export { default } from "./a";
export { default as named } from "./a";
export * from "./missing";
// @filename: c.ts
import def, { a, aa, ns, T, named, e, g, c } from "./b";
aa.foo;
ns.e.foo;
const t: T = 2;
named.foo;
e.foo;
g.foo;
def.foo;
// @filename: d.ts
export default class { x = 1 } export default interface I { y: 1 } export default function () {}
// @filename: e.ts
export default abstract class A { abstract m(): void }
import D from "./d";
new D().x.foo;
new A();
{ export const no = 1; }
function q() { import "x"; export {}; }
