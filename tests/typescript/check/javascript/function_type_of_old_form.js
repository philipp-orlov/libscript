// @allowJs: true
// @checkJs: true
// @filename: a.js
/**
 * @param {T} a
 * @template T
 * @returns {function(): T}
 */
function g(a) {
    return () => a
}
let s = g('hi')()
/** @typedef Flat
 * @property {string} name
 * @property {function(string)=} onSave
 */
export {};
