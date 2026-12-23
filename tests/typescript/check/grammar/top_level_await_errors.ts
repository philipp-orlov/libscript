// @filename: a.ts
export {};
class A { x = await {}; } foo; }
// @filename: b.ts
export {};
class A { x = await; } foo; }
// @filename: c.ts
export {};
let x = [await {}]; foo; }
// @filename: d.ts
export {};
class A { m() { await {}; } } foo; }
// @filename: e.ts
export {};
class A { x = 1 {}; await; } foo; }
// @filename: f.ts
export {};
await [0]; const a = await, b = 1; { } } label: x; }
// @filename: g.ts
export {};
foo; await; } foo; await; } bar; }
// @filename: h.ts
export {};
enum E { a = await {} } foo; }
// @filename: i.ts
export {};
let c = await; const a = await; let d = await; } foo; } await; bar; }
