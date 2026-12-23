// @module: esnext
// @resolveJsonModule: true
// @filename: d.json
{ "a": 1 }
// @filename: a.ts
export type T = 1; export const v = 1;
// @filename: main.ts
import d from "./d.json" with { type: "json" };
import { v } from "./a" with { type: "macro", other: "x" };
import e from "./d.json" with { type: 1 };
import type { T } from "./a" with { "resolution-mode": "import" };
import f from "./d.json" with { type: "json", type: "json" };
export { v as v2 } from "./a" with { type: x };
import("./d.json", { with: { type: "json" } }).then(m => m.default.a.foo);
import("./d.json", { with: { type: 1 } }); import("./d.json", { wth: {} });
d.a.foo;
