// @checkJs: true
// @filename: no.js
// @ts-nocheck
let a2 = 1; a2.zz; export const v = a2;
/** @type {Missing} */ export let w;
// @filename: ig.js
// @ts-ignore
let a = 1..zz;
// @ts-expect-error
let b = 1..zz;
// @ts-expect-error
let c = 1;
/* @ts-ignore */ let d = 1..zz;
/** @ts-ignore */
let e = 1..zz;
/** @ts-expect-error x */
let f = 1..zz;
{/* @ts-ignore */
let g = 1..zz; }
// @filename: use.js
import { v, w } from "./no.js"; v.zz; w.zz;
// @filename: many.js
// @ts-check
// @ts-nocheck
1..zz;
// @filename: many2.js
// @ts-nocheck
// @ts-check
1..zz;
