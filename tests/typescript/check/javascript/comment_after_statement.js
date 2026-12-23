// @checkJs: true
let a = 1; /** @type {string} */ let b = 2;
/** @type {string} */ let c = 3;
let d = 1; /** @typedef {number} N */
/** @typedef {number} M */ let e = 1;
/** @type {N} */
let f = "x";
/** @type {M} */
let g = "x";
function h(/** @type {string} */ x, /** @type {number} */ y) { x.foo; y.foo; }
h(1, "x");
/* @type {string} */
let i = 1;
/*** @type {string} */
let j = 1;
