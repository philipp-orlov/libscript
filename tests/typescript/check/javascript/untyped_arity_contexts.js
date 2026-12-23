// @checkJs: true
// @noImplicitAny: false
/** @type {() => any} */ let f1 = () => 1; const h = (a) => 1;
/** @type {(() => any)[]} */ const arr = [(a) => 1, h];
f1 = ((a) => 1); f1 = Math.random() ? (a) => 1 : h; f1 = h || ((a) => 1); f1 = (0, (a) => 1);
/** @type {string | (() => any)} */ let un = (a) => 1; un = h;
/** @type {{ (): any, (x: string): any }} */ let ov = (a) => 1; ov = h; ov = (a, b) => 1;
/** @template T @param {T} x @returns {T} */ function id(x) { return x; }
const z = id((a) => 1); z(); f1 = z; const z1 = id(h); z1(); f1 = z1; f1 = id((a) => 1);
const q = { n: (a) => 1, m(a) { }, f: function (a) { } }; f1 = q.n; f1 = q.m; f1 = q.f; q.n(); q.m(); q.f();
class K { constructor() { this.f = (a) => 1; } } K.prototype.foo = function (a) { }; f1 = new K().f; new K().f();
/** @type {any} */ let an; an = (a) => 1; const w2 = an = (a) => 1; w2(); f1 = w2;
/** @type {{ m(): any, n: () => any }} */ const o1 = { m: function (a) { }, n(a) { return 1; } };
/** @type {{ m: () => any }} */ const o2 = { m(a) { } };
/** @type {{ m: () => any }} */ let o3 = { m(a) { } }; o3 = { m(a, b) { } }; o3.m = (a) => 1; o3 = { m: (a) => 1 }; o3 = { get m() { return (a) => 1; } };
/** @type {(a: any) => any} */ const w = (a) => 1; f1 = w; w(); f1 = (a) => { };
/** @param {() => any} [cb] */ function d(cb = (a) => 1) { } d(h); d((a) => 1);
const { x1 = (a) => 1 } = { x1: f1 }; x1();
[(a) => 1, () => 1].forEach(g => { f1 = g; g(); });
const c2 = Math.random() ? (a) => 1 : () => 1; c2(); f1 = c2;
/** @satisfies {() => any} */ const sf = (a) => 1; sf(); f1 = sf;
const as = /** @type {() => any} */ ((a) => 1); as();
function dflt(cb = (a) => 1) { cb(); } dflt((a, b) => 1); dflt(() => 1);
let l = (a) => 1; l = (a, b) => 1; l = h; const h2 = (a, b) => 1; l = h2;
