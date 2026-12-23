// @target: es2019
const a = 1n;
const b = -1n;
const c = 2n ** 3n;
let d: bigint = 1;
type T = 1n | 2n;
const e: T = 3n;
const f: `${bigint}` = "1";
const g: `${bigint}` = "1.5";
const h: `${T}` = "3";
switch (e as T) { case 1n: e.foo; break; case 4n: }
const o = { 1n: 1 };
