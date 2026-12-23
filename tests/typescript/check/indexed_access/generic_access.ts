interface Ev { click: { x: number }; key: { code: string } }
function on<K extends keyof Ev>(k: K, f: (e: Ev[K]) => void) { const h: (e: Ev["click"]) => void = f; }
on("click", e => e.code);
on("key", e => e.code.foo);
on("drag", e => e);
function get<K extends keyof Ev>(e: Ev, k: K): Ev[K] { if (k === "click") return { x: 1 }; return e[k]; }
function both<K extends keyof Ev>(k: K, v: Ev[K]) { v.x; v.code; }
function setK<T>(o: T, k: keyof T, v: T[typeof k]) { o[k] = v; }
setK({ a: 1, b: "s" }, "a", "s");
setK({ a: 1, b: "s" }, "a", true);
type R<T, P extends string> = P extends keyof T ? T[P] : P extends `${infer H}.${infer U}` ? H extends keyof T ? R<T[H], U> : never : never;
declare function path<T, P extends string>(t: T, p: P): R<T, P>;
path({ a: { b: 1 } }, "a.b").length;
path({ a: { b: 1 } }, "a.c").foo;
declare const u: { a: 1 } | { a: 2; b: 3 };
u["b"];
type UB = (typeof u)["b"];
