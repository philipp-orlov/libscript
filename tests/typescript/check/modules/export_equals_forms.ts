// @module: commonjs
// @filename: fn.ts
function f(x: string): f.R { return { r: 1 }; }
namespace f { export interface R { r: number } export const extra = "x"; }
export = f;
// @filename: cls.ts
class K { a = 1; static s = 1; } export = K;
// @filename: obj.ts
const o = { a: 1, b: { c: "x" } }; export = o;
// @filename: both.ts
export const x = 1; export = 5;
// @filename: main.ts
import f = require("./fn");
import f2 from "./fn";
import * as f3 from "./fn";
import { extra, R, nope } from "./fn";
import K = require("./cls");
import K2 from "./cls";
import o = require("./obj");
import { a, b, z } from "./obj";
import * as o2 from "./obj";
f("a").r.foo;
f(1);
f2("a").r.foo;
f3("a");
extra.foo;
const r: f.R = { r: "x" };
new K().a.foo;
K2.s.foo;
o.b.c.foo;
o.z;
a.foo;
b.c.foo;
o2.a.foo;
o2.default.a.foo;
let k: K = 1;
import type T = require("./cls");
new T();
let t: T;
export import L = require("./cls");
import M = require("./both");
