// @checkJs: true
/**
 * Description with @param in text {@link Foo} and `@param {number} zz`.
 * @example
 * ```js
 * /** @type {number} *\/
 * @param {bad
 * ```
 * @param {{
 *   a: number,
 *   b: {
 *     c: string
 *   }
 * }} opts - the {weird options
 * @param {string} name - desc \{x}
 * @param {(a: number,
 *          b: string) => void} cb callback
 * @returns {string} text @notatag
 */
export function f(opts, name, cb) { opts.a.zz; opts.b.c.zz; name.zz; cb("s", 1); return 1; }
/**
 * @callback Handler
 * @param {Object} ev
 * @param {string} ev.type
 * @param {number} [ev.code]
 * @param {Object} ev.target
 * @param {string} ev.target.id
 * @returns {boolean}
 */
/** @type {Handler} */
export const h = (ev) => { ev.type.zz; ev.code.zz; ev.target.id.zz; return "s"; };
/**
 * @typedef {Object} Tree
 * @property {string} name
 * @property {Tree[]} [children]
 * @property {Object} meta
 * @property {number} meta.depth
 * @property {(n: Tree) => Tree} map
 * @property {"a" | "b"} kind the {kind}
 */
/** @type {Tree} */
export const t = { name: 1, children: [{ name: "x" }], meta: { depth: "s" }, map: (n) => n.zz, kind: "c" };
/** @type {Tree[]} */
export const ts = []; ts.map((t) => t.zz); for (const x of ts) x.zz;
/**
 * @template {Tree} T
 * @template {keyof T} K
 * @param {T} o
 * @param {K} k
 * @returns {T[K]}
 */
export function pick(o, k) { return o[k]; }
pick(t, "nope"); pick(t, "name").zz; pick(1, 2);
/** @param {...string} rest */
export function r(a, ...rest) { rest.zz; a.zz; } r(1, 2);
/**
 * @param {string} a first
 * @param b no type
 * @param {number=} c opt
 * @param {number} [d=5] def
 * @param {string|null} [e]
 */
export const arrow = (a, b, c, d, e) => { a.zz; b.zz; c.zz; d.zz; e.zz; }; arrow(); arrow("s", 1, "s"); arrow("s", 1, 1, "s", 1);
export class Q {
  /**
   * @param {number} x
   * @param {Q} [other]
   */
  constructor(x, other) { this.x = x; this.other = other; this.other.x.zz; }
  /** @type {Map<string, Q>} */
  static cache = new Map();
  /**
   * @template U
   * @param {(x: number) => U} fn
   */
  map(fn) { return fn(this.x); }
  /** @returns {this} */
  self() { return this; }
  /** @type {?string} */ nn = null;
  /** @type {import("./n1").Q | undefined} */
  z;
}
new Q("s").map((x) => String(x)).zz; Q.cache.get(1); new Q(1).self().zz; new Q(1).nn.zz; new Q(1).z.zz;
/** @type {Object<string, {a: number}>} */
export const dict = { x: { a: "s" } }; for (const k in dict) dict[k].zz;
/** @type {typeof Q} */
export const QQ = class {};
/** @type {InstanceType<typeof Q>} */
export let inst = 1;
/** @type {Partial<Tree> & { extra: number }} */
export let part = { name: "s" };
/** @type {T} */
export let noT;
/** @typedef {typeof t} TT */
/** @typedef {TT["kind"]} Kind */
/** @type {Kind} */
export let kd = "z";
try { } catch (/** @type {any} */ e) { e.zz; } try { } catch (/** @type {number} */ e) { e.zz; } try { } catch (e) { e.zz; }
for (/** @type {string} */ const s of [1]) s.zz;
/** @type {number} */
for (const s of ["x"]) s.zz;
let [/** @type {string} */ d1, d2 = 1] = [1, 2]; d1.zz;
/** @type {[number, string]} */
export const [t1, t2] = [1, 2]; t1.zz;
/** @type {{ a: string }} */
export const { a: aa } = { a: 1 }; aa.zz;
