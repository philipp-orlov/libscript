// @allowJs: true
// @filename: a.js
// @ts-check
/** @type {number} */ const n = "s";
// @ts-ignore
n.foo;
// @ts-expect-error
n.foo;
// @ts-expect-error
n.toFixed();
export {};
// @filename: b.js
/** @type {number} */ const n = "s"; export {};
// @filename: c.ts
// @ts-nocheck
const n: number = "s"; export {};
