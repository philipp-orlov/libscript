// @noUnusedParameters: true
export function a(x: 1, _y: 2, { z, w }: any, [v]: any, ...rest: 1[]) { return w; }
export const b = (x: 1, y: 2) => y;
export class C { m(x: 1) { } constructor(x: 1, public y: 2) { } set s(v: 1) { } abs(this: C, q: 1) { } }
export function d(x = 1, y = x) { }
export type F = (x: 1) => void;
export declare function e(x: 1): void;
export interface I { m(x: 1): void }
export function f({ a: { b, c: _c }, ...r }: any) { }
export const g = { m(x: 1) { }, n: function (x: 1) { } };
export function h(x: 1): 1;
export function h(x: 1, y?: 2) { return x; }
export function i(x: 1) { x = 1; }
export function j(x: 1) { return () => { const x = 2; return x; }; } [1].map((x, i) => i);
[1].forEach(function (x) { });
export function k<T>(x: T) { arguments; }
export function l([a, b] = [1, 2]) { return a; }
