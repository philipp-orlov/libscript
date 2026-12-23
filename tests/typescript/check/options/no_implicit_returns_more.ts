// @noImplicitReturns: true
function a(x: number) { if (x) return 1; }
function b(x: number) { if (x) return; }
function c(x: number): number | undefined { if (x) return 1; }
function d(x: number): void { if (x) return; }
const e = (x: number) => { if (x) return "a"; };
function f(x: number) { switch (x) { case 1: return 1; default: return 2; } }
function g(x: number) { switch (x) { case 1: return 1; } }
function h(x: number) { try { return 1; } catch { } }
function i(x: number) { if (x) return 1; else return; }
class K { get p() { if (this) return 1; } m(x: number) { while (x) return 1; } }
function j(x: number): any { if (x) return 1; }
async function k(x: number) { if (x) return 1; }
function* l(x: number) { if (x) return 1; }
function m(x: number) { if (x) return undefined; }
function n(x: 1 | 2) { switch (x) { case 1: return "a"; case 2: return "b"; } }
