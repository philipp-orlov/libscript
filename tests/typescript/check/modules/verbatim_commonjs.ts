// @verbatimModuleSyntax: true
// @module: commonjs
// @filename: a.ts
export const v = 1;
// @filename: b.ts
import { v } from "./a";
import type { v as t } from "./a";
import a = require("./a");
a.v.foo;
export default 1;
export type Q = 1;
