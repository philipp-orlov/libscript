function a(x: number): string { if (x) return "a"; }
function b(x: number): string { if (x) { return "a"; } else { throw 1; } }
function c(x: number): string { while (true) { if (x) return "a"; } }
function d(x: number): string { while (true) { if (x) break; } }
function e(x: number): string { do { return "a"; } while (x); }
function f(x: number): string { for (;;) { } }
function g(x: number): string { for (const y of [x]) { return "a"; } }
function h(x: number): string { switch (x) { case 1: return "a"; default: throw 1; } }
function i(x: number): string { l: { if (x) break l; return "a"; } }
function j(): string { }
function k(): any { }
function l(): unknown { }
function m(): string | undefined { }
function n(): never { }
function o(): never { throw 1; }
const p = (): string => { }; class Q { get x(): number { } m(): number { if (this.x) return 1; } }
function r(): number { return; } function s(): never { return 1 as never; }
