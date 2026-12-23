// @module: esnext
// @filename: a.ts
export const x = 1; export default class D { p = 1 }
// @filename: b.ts
async function f() {
  const m = await import("./a"); m.x.foo; new m.default().p.foo; m.nope;
  const { x, default: D, zz } = await import("./a"); x.foo;
  await import("./missing"); await import("nopkg"); await import(1); import(); import("a", {}, 1);
  const n: string = "x"; (await import(n)).anything; import("./a").then(m => m.x.foo);
}
type T = import("./a").default;
type U = typeof import("./a");
type V = import("./a").Nope;
type W = import("./a");
type X = typeof import("./a").x;
let t: T = { p: "s" }; let u: U; u!.x.foo; let x: X = 2; const lazy = () => import("./a"); lazy.foo;
