// @filename: types.d.ts
declare module "*.css" { const c: { [k: string]: string }; export default c; }
declare module "*.txt";
declare module "raw:*" { const s: string; export = s; }
declare module "ext" { export const e: 1; export type T = 2; const hidden: 3; }
declare module "ext" { export const e2: 2; }
declare module "dflt" { export default function f(): void; }
// @filename: main.ts
import css from "./a.css";
import * as txt from "b.txt";
import raw from "raw:x";
import { e, e2, T, hidden, nope } from "ext";
import f from "dflt";
import svg from "./a.svg";
import { x } from "./b.css";
css.any.foo; txt.x.y; raw.foo; e.foo; const t: T = 1; f().x; f(1);
