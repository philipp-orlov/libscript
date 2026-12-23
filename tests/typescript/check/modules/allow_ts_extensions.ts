// @module: esnext
// @allowImportingTsExtensions: true
// @filename: a.ts
export const a = 1;
// @filename: d.d.ts
export const d: 1;
// @filename: main.ts
import { a } from "./a.ts";
import { d } from "./d.d.ts";
import type { d as dt } from "./d.d.ts";
a.foo;
import q from "./q.ts";
