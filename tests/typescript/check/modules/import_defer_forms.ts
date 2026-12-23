// @module: esnext
// @filename: a.ts
export default function foo() {}
// @filename: b.ts
import defer foo from "./a";
import defer "./a.js";
