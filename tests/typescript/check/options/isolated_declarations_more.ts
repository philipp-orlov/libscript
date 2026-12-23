// @isolatedDeclarations: true
// @declaration: true
export const a = 1;
export const b = a + 1;
export const c = [1, 2];
export const d = [1, 2] as const;
export const e = { x: 1, m() { return 1; }, n: (x: number) => x, o: a, ...{ y: 1 } };
export function f() { return 1; }
export function g(x = 1, y = a, { z } = { z: 1 }): void { }
export class K { p = 1; q = f(); r: number = 2; m() { } get g() { return 1; } set s(v: 1) { } private h = f(); constructor(public t = a, u = 1) { } static v = "x"; [a] = 1; }
export default f();
export let h = f;
export const i = "a" as string;
export const j = -1;
export const k = `x${a}`;
export const { l, m } = { l: 1, m: 2 };
export enum E { a = 1, b = a, c = f() }
export const n = () => 1;
export const o = (x: number): number => x;
export const p = class { };
export const q = new Map<string, number>();
export type R = typeof b;
const priv = f();
export interface I extends K { }
export const s = null, t = undefined, u = /x/, v = Symbol();
export class L extends mk() { }
function mk() { return K; }
