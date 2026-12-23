// @module: commonjs
// @esModuleInterop: false
// @filename: fn.d.ts
declare function fn(x: number): number;
export = fn;
// @filename: cls.d.ts
declare class C { p: number }
declare namespace C { const s: string; }
export = C;
// @filename: main.ts
import fn from "./fn";
import * as fn2 from "./fn";
import C, { s } from "./cls";
import * as C2 from "./cls";
fn(1); fn2(1); new C(); new C2().p.foo; s.foo;
