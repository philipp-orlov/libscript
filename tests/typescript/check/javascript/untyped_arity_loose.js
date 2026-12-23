// @checkJs: true
// @strict: false
function f(a, b) { return 1; } f(); f(1); f(1, 2, 3);
/** @type {() => any} */ let f1 = (a) => 1; f1 = f;
/** @type {(x: number) => any} */ let f2 = f; f2 = (a, b) => 1;
class K { constructor(a) {} m(a, b) {} } new K(); new K(1).m(1); new K().m();
[1].map((a, b, c, d) => 1); [1].map(f); [1].forEach(function (a, b, c, d) {});
const o = { m(a) { return a; } }; o.m();
/** @param {number} a */ function g(a, b) {} g(); g(1);
function h() { return arguments.length; } h(1, 2);
/** @returns {number} */ function i(a) { return 1; } i(); /** @type {() => number} */ let i1 = i;
new Promise((resolve, reject) => resolve()); new Promise(resolve => { resolve(1); });
f.call(null); f.apply(null, []); f.bind(null, 1)();
/** @param {number=} a @param {string} b */ function j(a, b) {} j(); j(1);
/** @param {void} a */ function k(a) {} k();
/** @param {any} a */ function l(a) {} l();
