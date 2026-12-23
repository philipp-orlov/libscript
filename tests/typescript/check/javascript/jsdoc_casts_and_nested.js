// @checkJs: true
const el = /** @type {HTMLInputElement} */ (document.getElementById("x")); el.value.foo;
const n = /** @type {number} */ ("x");
const a = /** @type {any} */ (1).foo.bar;
const b = /** @type {string[]} */ ([]); b.push(1);
/** @type {Map<string, Set<number>>} */ const m = new Map(); m.get("a").add("x");
/** @type {[string, number]} */ const t = ["a", "b"];
/** @type {Record<"a" | "b", number>} */ const r = { a: 1 };
/** @type {{ x: number, y?: { z: string } }} */ const o = { x: 1, y: { z: 1 } };
/** @param {{ x: number }[]} list */ const f = list => list[0].x.foo;
/** @type {typeof f} */ const g = 1;
/** @type {string} */ let s; s = 1;
/** @type {!string} */ let u = null;
