// @allowJs: true
// @filename: plain.js
/** @type {number} */ let a = "s"; a.zz; missing();
let x: number = 1; function f(a?: number, b: string): void {} interface I {} type T = 1; enum E {} namespace N {}
class K<T> extends Array<T> implements I { private p; readonly q: number; static r?; public constructor(private z) { super(); } m?() {} abstract n(); declare o; override s() {} }
import type { A } from "./b"; export type { A }; import { type B } from "./b"; const as = a as number; const nn = a!; const sat = a satisfies number; f<number>(1);
abstract class Abs { } export = a; import r = require("x"); function ov(a); function ov(a) {}
const { q: number } = {}; for (const z of []) { }
let v = <number>a;
// @filename: b.ts
export type A = 1; export type B = 2;
