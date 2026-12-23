// @checkJs: true
/** @enum {Foo} */ const A = { a: 1 };
/** @enum { */ const B = { a: 1 };
/** @enum {number */ const C = { a: 1 };
/** @enum number */ const D = { a: 1 };
/** @throws {Foo */ function f() {}
/** @throws {Foo} */ function g() {}
/** @throws { */ function h() {}
/** @exception {Foo.} */ function i() {}
/** @class */ function K() { this.a = 1; } new K().a;
/** @constructor @this {K} */ function L() { this.a = 1; }
/** @see {Foo */ function m() {}
/** @see {@link Foo} */ function n() {}
/** @default {x */ function p() {}
/** @unknown {x */ function q() {}
/** @enum {number
 */ const E = 1;
/** @enum {=} */ const F = 1;
