// @module: esnext
// @filename: e.d.ts
type A = "css"; declare module "*.css" with { type: A } { const s: 1; export const p: string; }
declare module "*.css" with { type: "css" } { export const p: number; }
declare module "foo" with { type: "css" } { export const p: number; }
declare module "bar" with { type: "css" };
declare module "*.s" with { type: string } { export const p: "anystring"; }
declare module "*.u" with { type: "a" | "b" } { export const p: "union"; }
declare module "*.o" with { type?: "a" } { export const p: "optional"; }
declare module "*.m" with { type(): "a" } { export const p: "method"; }
declare module "*.e" with { } { export const p: "empty"; }
declare module "*.e" { export const q: "e2"; }
declare module "*.ee" with { } { export const p: "empty"; }
declare module "*.n" with { type: "x" };
declare module "*.d" with { type: "x" } { export const p: 1; }
// @filename: f.d.ts
declare module "*.d" with { type: "x" } { export const p: 1; export const pp: "x"; }
// @filename: a.ts
import * as a from "x.css" with { type: "css" }; a.p.foo;
import * as b from "foo" with { type: "css" }; b.p.foo;
import * as c from "foo"; c.p.foo;
import * as d from "bar" with { type: "css" }; d.p.foo; 
import * as e from "x.s" with { type: "zz" }; e.p.foo;
import * as f from "x.u" with { type: "b" }; f.p.foo;
import * as g from "x.o"; g.p.foo;
import * as g2 from "x.o" with { type: "b" }; g2.p.foo;
import * as h from "x.m" with { type: "b" }; h.p.foo;
import * as i from "x.e"; i.p.foo; i.q.foo;
import * as j from "x.ee"; j.p.foo; j.foo;
import * as k from "x.n" with { type: "x" }; k.p.foo; let kk: null = k;
import * as l from "x.d" with { type: "x" }; l.p.foo; l.pp.foo; l.foo; let ll: null = { g, i, f, e };
import * as m from "*.d" with { type: "x" }; m.foo;
import * as n from "*.d"; n.foo;
