// @filename: a.ts
export const alpha = 1;
export function beta() { }
const hidden = 1;
export { hidden as shown };
export type Gamma = 1;
export default 5;
// @filename: b.ts
import { alhpa } from "./a";
import { hidden } from "./a";
import { shown, gamma } from "./a";
import dflt, { nope } from "./a";
import * as a from "./a"; a.alhpa; a.hidden; a.default.foo; let x: a.Gama; let y: a.alpha;
export { bata } from "./a";
export { zz } from "./a";
export { q };
import { x as z } from "./missing";
import "./missing2";
export * from "./missing3";
import w = require("./missing4");
import("./missing5");
let v: import("./a").Nope;
let u: import("./missing6").T;
