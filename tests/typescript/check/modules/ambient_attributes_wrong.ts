// @module: esnext
// @filename: e.d.ts
declare module "foo" with { type: "css" } { const s: 1; export default s; }
declare module "*.a" with { type?: "css" } { const s: 1; export default s; }
declare module "*.a" with { readonly type: "css" } { const s: 1; export default s; }
declare module "*.a" with { type: string } { const s: 1; export default s; }
declare module "*.a" with { type } { const s: 1; export default s; }
declare module "*.a" with { type(): "x" } { const s: 1; export default s; }
declare module "*.a" with { [x: string]: "x" } { const s: 1; export default s; }
declare module "*.a" with { ["type"]: "x" } { const s: 1; export default s; }
declare module "*.a" with { "type": "x", 1: "a" } { const s: 1; export default s; }
declare module "*.a" with { "resolution-mode": "import" } { const s: 1; export default s; }
declare module "*.a" with { type: "a", type: "b" } { const s: 1; export default s; }
declare module "*.a" with { type: 'a' | "b" } { const s: 1; export default s; }
declare module "*.a" with { type: `a` } { const s: 1; export default s; }
declare module "*.a" with { type: 1 } { const s: 1; export default s; }
declare module "*.a" with { } { const s: 1; export default s; }
declare module "*.b" with { };
namespace N with { type: "a" } { }
declare global with { type: "a" } { }
// @filename: a.ts
export {};
declare module "./b" with { type: "a" } { export const z: 1; }
declare module "*.zz" with { type: "a" } { export const z: 1; }
declare module "*.zz" with { type?: string } { export const z: 1; }
// @filename: b.ts
export const q = 1;
