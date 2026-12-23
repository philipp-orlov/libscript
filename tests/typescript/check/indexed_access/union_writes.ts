interface O { a: number; b: string; c: boolean }
declare const o: O; declare let k: keyof O; declare const v: O[keyof O];
o[k] = v; o[k] = 1; o[k] = null!;
function f<K extends keyof O>(k: K, v: O[K]) { o[k] = v; o[k] = 1; const x: number | string | boolean = o[k]; const y: number = o[k]; v = o.a; }
f("a", 1); f("a", "x"); f(k, "x"); f<"a" | "b">("a", "x");
for (const k in o) { o[k]; }
for (const k of Object.keys(o)) { o[k]; }
for (const k of Object.keys(o) as (keyof O)[]) { o[k].foo; }
const ab: "a" | "b" = Math.random() ? "a" : "b"; o[ab] = 1; const same = { ...o, [ab]: 1 }; same.a.foo;
