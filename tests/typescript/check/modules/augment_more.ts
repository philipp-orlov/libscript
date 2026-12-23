// @filename: lib.ts
export interface Opts { a: 1 }
export class K { m() { return 1; } }
export const v = 1;
export type T = 1;
export enum E { a }
// @filename: aug.ts
import { Opts, K } from "./lib";
declare module "./lib" { interface Opts { b: 2 } interface K { n(): string } const extra: number; type T = 2; enum E { b = 1 } namespace NS { const q: 1; } interface New { z: 1 } }
K.prototype.n = function () { this.m().foo; return 1; };
// @filename: main.ts
import { Opts, K, extra, New, NS, E } from "./lib";
import "./aug";
const o: Opts = { a: 1 };
o.b.foo;
new K().n().foo;
extra.foo;
const n: New = { z: 2 };
NS.q.foo;
E.b.foo;
declare module "./none" { interface X { } }
declare module "fs2" { export const a: 1; }
import { a } from "fs2";
a.foo;
declare global { interface Array<T> { mine(): T } } [1].mine().foo;
