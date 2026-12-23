declare const a: Uppercase<"abc" | "dEf">; a.foo;
declare const b: Capitalize<"hello world">; b.foo;
declare const c: Uncapitalize<"HELLO">; c.foo;
declare const d: Lowercase<`A${string}B`>; d.foo;
declare const e: Uppercase<string>; e.foo;
const f: Uppercase<string> = "abc";
const g: Uppercase<string> = "ABC";
const h: Lowercase<`x${number}`> = "X1";
type I = Uppercase<1>;
type J<T extends string> = `${Uppercase<T>}_${Lowercase<T>}`; declare const j: J<"aB">; j.foo;
function k<T extends string>(x: Uppercase<T>, y: T) { x = y; y = x; const s: string = x; x.foo; }
type L = intrinsic;
