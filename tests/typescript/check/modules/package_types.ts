// @filename: node_modules/one/package.json
{ "name": "one", "version": "1.0.0", "types": "lib/main.d.ts" }
// @filename: node_modules/one/lib/main.d.ts
export * from "./part"; export declare function one(x: string): number;
// @filename: node_modules/one/lib/part.d.ts
export interface Part { p: 1 }
// @filename: node_modules/two/index.d.ts
declare function two(): two.T; declare namespace two { interface T { t: 1 } } export = two;
// @filename: node_modules/@types/three/index.d.ts
export const three: 3;
// @filename: node_modules/three/package.json
{ "name": "three", "main": "./three.js" }
// @filename: node_modules/three/three.js
exports.three = 3;
// @filename: node_modules/@types/scope__pkg/index.d.ts
export const s: "s";
// @filename: node_modules/four/package.json
{ "name": "four", "main": "./four.js" }
// @filename: node_modules/four/four.js
exports.four = 4;
// @filename: main.ts
import { one, Part } from "one";
import two from "two";
import { three } from "three";
import { s } from "@scope/pkg";
import { four } from "four";
import { p } from "one/lib/part";
import x from "one/lib/none";
import y from "five";
import z from "@scope/none";
one(1).foo; const q: Part = { p: 2 }; two().t.foo; three.foo; s.foo; four.foo;
