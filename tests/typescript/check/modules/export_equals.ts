// @module: commonjs
// @filename: fn.ts
function fn(x: number) { return x; }
namespace fn { export const prop = 1; export interface Opts { a: 1 } }
export = fn;
// @filename: val.ts
export = { a: 1, b: "s" };
// @filename: both.ts
export const z = 1;
export = 5;
// @filename: main.ts
import fn = require("./fn");
import * as ns from "./fn";
import def from "./fn";
import { prop, Opts, nope } from "./fn";
import val from "./val";
import * as val2 from "./val";
import { a } from "./val";
import miss = require("./miss");
fn("s"); fn.prop.foo; ns(1); ns.prop.foo; def("s"); prop.foo;
const o: Opts = { a: 2 };
val.a.foo; val2.b.foo; val2.default.a; a;
export import again = require("./fn");
