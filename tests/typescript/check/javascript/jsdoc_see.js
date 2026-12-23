// @checkJs: true
/** @see */ const a1 = 1;
/** @see 123 */ const a2 = 1;
/** @see http://foo.bar */ const a3 = 1;
/** @see {Foo.} */ const a4 = 1;
/** @see Foo#bar */ const a5 = 1;
/** @see {Foo#bar baz} */ const a6 = 1;
/** @see [x](y) */ const a7 = 1;
/** @see "x" */ const a8 = 1;
/** @see class */ const a9 = 1;
/** @see {class} */ const a10 = 1;
/** @see {@link */ const a11 = 1;
/** @see {} */ const a12 = 1;
/** @see Foo. */ const a13 = 1;
/** @see - text */ const a14 = 1;
/**
 * @see
 * Foo
 * @see
 */ const a15 = 1;
/** @link */ const b = 1;
/** @author */ const c = 1;
/** @author X <a */ const d = 1;
/** @ */ const e = 1;
/** @1 */ const f = 1;
/** {@link x */ const g = 1;
/** @type {number} */ /** @see x */ const h = "s";
