// @resolveJsonModule: true
// @filename: a.ts
export const a = 1;
// @filename: d.json
{ "x": 1 }
// @filename: main.ts
import defer * as ns from "./a";
import d from "./d.json" with { type: "json" };
import e from "./d.json" with { type: json };
import { a } from "./a" with { type: "css", type: "x" };
import type { a as b } from "./a" with { "resolution-mode": "import" };
export { a as c } from "./a" with { k: 1 };
ns.a.foo;
d.x.foo;
const x = await import("./a", { with: { type: 1 } });
import("./a", {}, 1);
import(1);
import();
