// @module: esnext
// @filename: e.ts
declare module "*.css" with { type: "css" } { const s: 1; export default s; export const p: string; }
declare module "*.css" with { type: "css" } { export const q: 1; export const p: number; }
declare module "*.css" with { "type": "css" } { let q: 2; export { q }; }
declare module "*.two" with { a: "1", b: "2" } { export const q: 1; }
declare module "*.two" with { b: "2", a: "1" } { export const q: 3; export const r: 1; }
declare module "*.css" { export const q: 5; }
declare module "*.css" with {} { export const q: 6; }
// @filename: a.ts
import * as a from "x.css" with { type: "css" }; a.q.foo; a.p.foo; a;
import * as b from "x.two" with { a: "1", b: "2" }; b.q.foo; b.r.foo;
import * as c from "x.css"; c.q.foo; let n: null = a; n = b; n = c;
