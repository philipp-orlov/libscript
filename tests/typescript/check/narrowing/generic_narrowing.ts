function a<T>(x: T | null) { if (x) x.foo; if (x !== null) { const y: T = x; const z: {} = x; } }
function b<T extends string | undefined>(x: T) { if (x) x.length.foo; else x.foo; const y: string = x ?? "a"; }
function c<T extends { k: "a"; v: 1 } | { k: "b"; w: 2 }>(x: T) { if (x.k === "a") { x.v.foo; x.w; } }
function d<K extends "a" | "b">(k: K, o: { a: string; b: number }) { if (k === "a") { o[k].foo; const z: "a" = k; } return o[k].foo; }
function e<T extends unknown[]>(x: T | string) { if (Array.isArray(x)) x.length.foo; else x.foo; if (typeof x === "string") x.foo; }
function f<T extends object | string>(x: T) { if (typeof x === "object") x.foo; else x.length.foo; }
function g<T extends Date | number>(x: T) { if (x instanceof Date) x.getTime().foo; else x.toFixed().foo; }
function h<T extends boolean>(x: T): T extends true ? 1 : 0 { return x ? 1 : 0; }
