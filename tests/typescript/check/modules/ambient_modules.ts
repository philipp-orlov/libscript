// @filename: types.d.ts
declare module "foo" { export const a: number; export default function (x: string): void; }
declare module "foo" { export const b: string; }
declare module "short";
declare module "*.css" { const c: { [k: string]: string }; export default c; }
declare module "*.svg" { export const url: string; }
declare module "eq" { class K { v: 1 } export = K; }
declare module "./relative" { export const r: 1; }
declare module "outer" { import { a } from "foo"; export { a }; export * from "foo"; const hidden: 1; }
// @filename: main.ts
import foo, { a, b, c } from "foo";
import anything, { whatever } from "short";
import css from "./x.css";
import { url, nope } from "../img/y.svg";
import K from "eq";
import { a as a2, hidden } from "outer";
foo(1); a.foo; b.foo; anything.x.y; whatever(); css.foo.bar; url.foo; new K().v.foo; a2.foo;
import {} from "unknown-module"; import x from "./x.txt";
import { r } from "./relative";
