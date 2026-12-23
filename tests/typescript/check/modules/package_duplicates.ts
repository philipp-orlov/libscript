// The same name and version in several node_modules directories: the first one stands for all.
// @target: es2022
// @module: esnext
// @lib: esnext
// @moduleResolution: bundler
// @strict: true
// @filename: node_modules/shared/package.json
{ "name": "shared", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/shared/index.d.ts
export declare class Box { private secret: number; }
export type Broken = Missing;
// @filename: node_modules/one/package.json
{ "name": "one", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/one/index.d.ts
import { Box } from "shared";
export declare const one: Box;
// @filename: node_modules/one/node_modules/shared/package.json
{ "name": "shared", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/one/node_modules/shared/index.d.ts
export declare class Box { private secret: number; }
export type Broken = Missing;
// @filename: node_modules/two/package.json
{ "name": "two", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/two/index.d.ts
import { Box } from "shared";
export declare const two: Box;
// @filename: node_modules/two/node_modules/shared/package.json
{ "name": "shared", "version": "2.0.0", "types": "index.d.ts" }
// @filename: node_modules/two/node_modules/shared/index.d.ts
export declare class Box { private secret: number; }
export type AlsoBroken = Missing;
// @filename: main.ts
import { one } from "one";
import { two } from "two";
import { Box } from "shared";
export let box: Box = one;
box = two;
