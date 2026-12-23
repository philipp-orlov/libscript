type Opt<T> = { [K in keyof T]?: T[K] };
const a: Opt<[number, string]> = ["s"];
const b: Opt<number[]> = [1, undefined, "s"];
const c: Opt<string> = 1;
const d: Opt<{ a: 1 } | { b: 2 }> = { a: 2 };
type Wrap<T> = { [K in keyof T]: { v: T[K] } };
const e: Wrap<[1, 2]> = [{ v: 1 }, { v: 1 }];
const f: Wrap<readonly [1]> = [{ v: 1 }];
f[0] = { v: 1 };
function g<T>(x: Opt<T>, y: T, k: keyof T) { x = y; y = x; x[k].foo; x[k] = y[k]; y[k] = x[k]; }
function h<T extends U, U>(a: { [K in keyof T]: T[K] }, b: { [K in keyof U]: U[K] }) { b = a; a = b; }
type Rm<T> = { [K in keyof T as Exclude<K, "k">]: T[K] };
const i: Rm<{ k: 1; z: 2 }> = { k: 1, z: 2 };
type Keys<T> = { [K in keyof T]: K }[keyof T];
const j: Keys<{ q: 1; w: 2 }> = "e";
type Mod<T> = { [K in keyof T]: T[K] extends Function ? never : T[K] };
declare const m: Mod<{ f(): void; n: 1 }>;
m.f();
