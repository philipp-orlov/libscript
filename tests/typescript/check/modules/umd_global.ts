// @filename: umd.d.ts
export as namespace Umd; export const v: number; export interface T { a: 1 }
// @filename: script.ts
Umd.v.foo; let t: Umd.T = { a: 2 };
// @filename: mod.ts
export {}; Umd.v; let t: Umd.T; import * as U from "./umd"; U.v.foo; export as namespace Foo;
