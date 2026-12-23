interface D { [k: string]: number; length: number; name: string }
interface N { [i: number]: string; 0: "x"; 1: number; foo: boolean }
interface Both { [k: string]: string | number; [i: number]: string }
interface Bad { [k: string]: string; [i: number]: number }
declare const d: { [k: string]: number };
d.anything.toFixed();
d["x"] = "s";
d[1] = 1;
declare const n: { [i: number]: string };
n[0].length;
n["0"].length;
n["foo"];
n.foo;
const s: { [k: string]: number } = { a: 1, "b": "x", [1]: 2, ["c"]: true };
type Tmpl = { [k: `data-${string}`]: string; [s: symbol]: number };
const t: Tmpl = { "data-x": "1", "data-y": 2, other: 1, [Symbol.iterator]: 1 };
interface Src { a: number }
declare const src: Src;
const idx: { [k: string]: number } = src;
type SrcT = { a: number };
declare const srcT: SrcT;
const idx2: { [k: string]: number } = srcT;
type Dup = { [k: string]: 1; [j: string]: 1 };
type BadKey = { [k: boolean]: 1; [k: "a" | "b"]: 1 };
