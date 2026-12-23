// @skipLibCheck: true
// @filename: bad.d.ts
declare const x: Missing; interface A { a: number } interface A { a: string } declare function f() { }
// @filename: main.ts
x.foo; declare const a: A; a.a.foo;
