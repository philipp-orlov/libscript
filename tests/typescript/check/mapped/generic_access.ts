function a<T>(p: Partial<T>, r: Readonly<T>, t: T) { p = t; t = p; r = t; t = r; p.foo; }
function b<T, K extends keyof T>(p: Pick<T, K>, t: T, k: K) { p = t; t = p; p[k] = t[k]; t[k] = p[k]; p[k].foo; }
function c<T extends { a: 1 }>(p: Partial<T>, q: Required<T>) { p.a.foo; q.a.foo; const x: Partial<T> = { a: 1 }; const y: Partial<T> = {}; }
function d<K extends string>(r: Record<K, number>, k: K) { r[k].foo; r.foo; r[k] = "a"; r = {}; const s: Record<string, number> = r; }
function e<T>(m: { [K in keyof T]: T[K][] }, k: keyof T) { m[k].push(1); m[k].foo; for (const j in m) m[j].foo; }
function f<T extends string>(m: { [K in T]?: 1 }, k: T) { m[k].foo; m[k] = 2; }
