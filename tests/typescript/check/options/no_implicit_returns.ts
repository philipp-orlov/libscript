// @noImplicitReturns: true
export function a(x: boolean) { if (x) { return 1; } }
export function b(x: number) { switch (x) { case 1: return 1; default: } }
export function c(x: boolean): number | undefined { if (x) return 1; }
export function d(x: boolean): void { if (x) return; }
export function e(x: boolean): any { if (x) return 1; }
export function f(x: boolean) { if (x) return 1; return; }
export function g(x: boolean) { if (x) return undefined; }
export const h = (x: boolean) => { if (x) return 1; };
export async function i(x: boolean) { if (x) return 1; }
export class K { get v() { if (Math.random()) return 1; } m(x: 1) { try { return 1; } catch {} } }
export function j(x: boolean): undefined | 1 { if (x) return; }
export function k(x: 1 | 2) { switch (x) { case 1: return 1; case 2: return 2; } }
export function l() { return; } [1].map(x => { if (x) return 1; });
