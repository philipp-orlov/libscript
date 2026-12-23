// @noResolve: true
// @filename: a.ts
export const a = 1;
// @filename: b.ts
import { a } from "./a"; import { c } from "./c"; a.foo; import x from "pkg"; /// <reference path="./q.d.ts" />
