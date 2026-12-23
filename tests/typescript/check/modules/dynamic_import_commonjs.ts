// @module: commonjs
// @target: es2015
// @filename: a.ts
export const x = 1; export default 2;
// @filename: b.ts
export async function f() { const m = await import("./a"); m.default.foo; m.x.foo; }
const top = await import("./a"); await 1; for await (const x of []) {}
