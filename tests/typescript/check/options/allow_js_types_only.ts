// @allowJs: true
// @checkJs: false
// @filename: a.js
export const n = 1; export function f(a, b) { return a + b; } n.foo; /** @type {string} */ export const s = 1; export class K { constructor() { this.v = 1; } }
// @filename: main.ts
import { n, f, s, K, none } from "./a"; n.foo; f(1); f(1, 2, 3); s.foo; new K().v.foo; new K(1);
