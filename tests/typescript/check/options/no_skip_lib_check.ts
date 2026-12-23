// @filename: bad.d.ts
declare const x: Missing;
interface A { a: number }
interface A { a: string }
declare const y = 1 + 1;
export as namespace Q;
// @filename: main.ts
x.foo;
