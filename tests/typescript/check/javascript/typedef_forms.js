// @checkJs: true
/** @typedef {string | number} Id */
/**
 * @typedef {Object} User
 * @property {Id} id the id
 * @property {string} [nick]
 * @property {Object} addr
 * @property {string} addr.city
 * @property {() => void} go
 */
/** @type {User} */ const u = { id: true, addr: { city: 1 }, go() { } }; u.nick.length; u.addr.city.foo; u.zip;
/** @typedef {{ a: 1 }} Rec
 * @typedef {Rec & { b: 2 }} Rec2 */
/** @type {Rec2} */ const r = { a: 1 };
/** @type {Missing} */ let m; /** @type {User[]} */ const us = [1]; /** @type {import("./none").X} */ let x; /** @type {typeof u} */ let y = 1; /** @type {keyof User} */ let z = "nope";
