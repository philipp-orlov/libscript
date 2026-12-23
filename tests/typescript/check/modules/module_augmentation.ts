// @filename: lib.ts
export class Thing { a = 1 }
export interface Opts { x: number }
export default class Def {}
export type Alias = 1;
// @filename: aug.ts
import { Thing, Opts } from "./lib";
declare module "./lib" {
  interface Thing { extra(): string }
  interface Opts { y: string }
  interface NewOne { n: 1 }
  export function added(): number;
  export default interface Def2 { z: 1 }
  interface Alias { q: 1 }
}
Thing.prototype.extra = function () { return this.a; };
const o: Opts = { x: 1 };
new Thing().extra().foo;
declare module "./nothing" { interface X {} }
declare module "ambient" { export const v: 1; }
// @filename: main.ts
import { added, NewOne, Thing } from "./lib";
import "./aug";
added().foo; new Thing().extra(1); const n: NewOne = { n: 2 };
import { v } from "ambient";
