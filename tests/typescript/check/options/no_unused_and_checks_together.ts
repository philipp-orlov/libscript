// @noUnusedLocals: true
// @noUnusedParameters: true
// @noImplicitReturns: true
// @noImplicitOverride: true
// @noFallthroughCasesInSwitch: true
// @noUncheckedIndexedAccess: true
// @exactOptionalPropertyTypes: true
// @noPropertyAccessFromIndexSignature: true
// @allowUnreachableCode: false
// @allowUnusedLabels: false
class A { m(x: number) { return 1; } }
export class B extends A { m(y: number) { return 2; } }
const u = 1;
export function f(a: { p?: 1; [k: string]: unknown }, b: string[]) { x: if (b[0]) { a.p = undefined; a.q; switch (b.length) { case 1: a.p; case 2: return 1; } } b[1].length; return; a; }
import { unused } from "./none";
