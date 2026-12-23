// @module: esnext
// @filename: e.d.ts
declare module "*.css" with { type: "css" } { const s: CSSStyleSheet; export default s; }
declare module "*.css" with { type: "text" } { const s: string; export default s; }
declare module "*.css" { const s: number; export default s; }
declare module "*" with { type: "text" } { const s: "any text"; export default s; }
declare module "*.b" with { type: "b"; other: "x" } { const s: "b"; export default s; }
declare module "*.e" with { type: "b"; other: "x" };
// @filename: a.ts
import a from "./x.css" with { type: "css" };
import b from "./x.css" with { type: "text" };
import c from "./x.css";
import d from "./x.txt" with { type: "text" };
import e from "./x.css" with { type: "nope" };
import f from "./x.b" with { type: "b" };
import g from "./x.b" with { type: "b", other: "x" };
import g2 from "./x.b" with { other: "x", type: "b" };
import g3 from "./x.b" with { other: "x", type: "b", more: "z" };
import h from "./x.b";
import i from "./x.txt";
import j from "./x.e" with { type: "b", other: "x" };
a.x; b.x; c.x; d.x; e.x; f.x; g.x; g2.x; g3.x; h.x; i.x; j.x;
import("./x.css", { with: { type: "text" } }).then(m => m.default.foo);
import("./x.css", { with: { type: "css" } }).then(m => m.default.foo);
import("./x.css").then(m => m.default.foo);
type T1 = typeof import("./x.css", { with: { type: "text" } }).default; const t1: T1 = 1;
type T2 = typeof import("./x.css").default; const t2: T2 = "";
export { default as z } from "./x.css" with { type: "text" };
