type Hex = `#${string}`; type Px = `${number}px`; type Ver = `v${bigint}.${number}`; type Yes = `is${boolean}`;
let a: Hex = "#fff"; a = "fff";
let b: Px = "1px"; b = "1.5px"; b = "px"; b = "1 px"; b = "0x1px"; b = "-1px"; b = "1e3px";
let c: Ver = "v1.2"; c = "v1.x"; c = "v1.5.2";
let d: Yes = "istrue"; d = "ismaybe";
d.foo;
const e: Record<`data-${string}`, number> = { "data-a": 1, "date-b": 2, "data-c": "x" };
e["data-z"].foo; e["zz"];
declare let s: string; a = s; a = `#${s}`; s = a;
function f(x: Hex | "none") { if (x === "none") x.foo; else x.foo; if (x.startsWith("#")) x.foo; }
let g: `${"a" | "b"}-${1 | 2}` = "a-3";
let h: `${Hex}!` = "#a";
h = a;
let i: Uppercase<string> = "abc";
i = "ABC";
let j: Capitalize<Lowercase<string>> = "aB";
