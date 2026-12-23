// @module: esnext
// @filename: a.ts
const x = { a: 1 };
export = x;
// @filename: b.ts
import x = require("./a");
import y from "./a";
import { a } from "./a";
import type z = require("./a");
export { x, y, z };
y.a.foo; a.foo;
