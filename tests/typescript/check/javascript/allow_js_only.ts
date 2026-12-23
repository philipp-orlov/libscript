// @allowJs: true
// @filename: a.js
const x = 1; x = 2; x.foo; let y; let y; export const v = 1; if (
// @filename: b.js
/** @type {number} */ export const n = "s"; n.foo; const c = 1; c = 2;
// @filename: main.ts
import { n } from "./b"; n.foo;
