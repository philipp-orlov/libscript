// @filename: decl.d.ts
interface Window { app: { v: number } }
interface Array<T> { last(): T | undefined }
interface String { shout(): string }
interface ArrayConstructor { make<T>(x: T): T[] }
interface Date { app: 1 }
declare var app: { v: string };
// @filename: main.ts
window.app.v.foo;
app.v.foo;
[1].last().foo;
"x".shout().foo;
Array.make(1).foo;
new Date().app.foo;
const w: Window = {};
[1].lats();
(["a"] as readonly string[]).last();
globalThis.app.v.foo;
