// @filename: lib.ts
export interface Opts { a: 1 }
// @filename: main.ts
import { Opts } from "./lib";
declare module "./lib" { interface Opts { b: 2 } export default 1; }
declare const o: Opts;
o.a.foo;
o.b.foo;
declare module "./lib" { export interface Opts { c: 3 } export { o }; export * from "./lib"; }
o.c.foo;
