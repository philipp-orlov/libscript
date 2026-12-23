interface O { a: 1; b?: "x"; [k: number]: Date }
declare const o: O;
declare const k: "a" | "b";
declare const s: string;
declare const n: number;
declare const sym: unique symbol;
o["a"].foo; o["c"]; o[k].foo; o[s]; o[n].foo; o["1"].foo; o[1].foo; o["01"]; o[sym]; o[{}]; o[null]; o[undefined!];
const e: { [x: string]: number } = {}; e.any.foo; e["x"].foo; e[1].foo; e[sym]; e[Symbol.iterator];
const t: [1, 2] = [1, 2]; t[0].foo; t[2]; t["1"].foo; t["2"]; t[n].foo; t[-1]; t[0.5];
declare const u: { a: 1 } | { a: "s" }; u["a"].foo; u[k];
declare const a: string[]; a["0"].foo; a["foo"]; a[s]; a.length.foo; "abc"[0].foo; "abc"["x"]; "abc"[s];
