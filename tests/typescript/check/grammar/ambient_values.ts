declare const a = 1;
declare const b = "x", c = -1, d = 1n, e = true;
declare const f: number = 1;
declare let g = 1;
declare const h = [1];
declare const i = `x`;
declare enum E { a = 1, b, c = "x".length }
declare const j = E.a;
declare class K { x = 1; readonly y = 1; static readonly z = "a"; m() { } }
declare function l() { }
declare namespace N { const m = 1; let n = 2; function o() { } x = 1; }
