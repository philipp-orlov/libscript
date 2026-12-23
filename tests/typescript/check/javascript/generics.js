// @checkJs: true
/**
 * @template T
 * @param {T} x
 * @returns {T}
 */
function id(x) { return x; }
id(1).foo; id("a").foo;
/**
 * @template {string} K
 * @template [V=number]
 * @param {K} k
 * @param {V} v
 * @returns {{ k: K, v: V }}
 */
function rec(k, v) { return { k, v }; }
rec(1, 2); rec("a", 2).v.foo; rec("a", 2).b;
/** @template T */
class Box {
  /** @param {T} v */
  constructor(v) { this.v = v; }
  /** @returns {T} */
  get() { return this.v; }
  /**
   * @template U
   * @param {(x: T) => U} f
   * @returns {Box<U>}
   */
  map(f) { return new Box(f(this.v)); }
}
new Box(1).get().foo;
new Box("a").map(x => x.length).get().foo;
/** @extends {Box<string>} */
class SBox extends Box { up() { return this.v.foo; } }
/** @augments {Box<number>} */
class NBox extends Box { up() { return this.v.foo; } }
class PBox extends Box {}
/**
 * @template T, U
 * @param {T[]} xs
 * @param {(x: T) => U} f
 */
function map(xs, f) { return xs.map(f); }
map([1], x => x + "").map(s => s.foo);
