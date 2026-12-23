// @target: es2015
// @lib: es5
// @filename: a.d.ts
declare module "both" { import * as part from "part"; export { part }; }
// @filename: b.d.ts
declare module "both" { export const part: number; }
// @filename: node_modules/part/index.d.ts
declare const part: { items: string[]; other: [number, string] };
export = part;
// @filename: main.ts
import * as part from "part";
const n: number = part.items[0];
