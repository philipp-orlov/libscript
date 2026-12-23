// @noImplicitReturns: true
function a(): number { }
function b(x: boolean): number { if (x) return 1; }
function c(x: boolean) { if (x) return 1; }
function d(): void { return 1; }
function e(): undefined { }
function f(x: boolean) { if (x) return; return 1; }
function g(): string { return; }
function h(): never { }
function i(): never { throw 1; }
const j: () => number = () => { };
const k: () => number = () => "s";
const l: () => { a: number } = () => ({ a: "s" });
const m = (): { a: number } => ({ a: 1, b: 2 });
function n(): number { while (true) {} }
function o(x: 1 | 2): number { switch (x) { case 1: return 1; case 2: return 2; } }
function p(): number | void { }
function q(): any { }
async function r(): Promise<number> { }
function* s(): Generator<number> { yield "s"; }
const t: () => void = () => 1;
function u(): number { try { return 1; } finally { } }
