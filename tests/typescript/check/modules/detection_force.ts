// @moduleDetection: force
// @filename: a.ts
const x = 1; const name = 2; await 1;
// @filename: b.ts
const x = 2; x.foo; name.foo;
