// @allowJs: true
// @checkJs: true
// @filename: main.js
/** @template {{ a: number | string }} T */
class Base {
  /** @param {T} value */
  constructor(value) {
    this.value = value;
  }
}
/** @extends {Base<{ a: string, b: string[] }>} */
export class Good extends Base {}
/**
 * @extends {Base<{
 *   a: boolean,
 * }>}
 */
export class Bad extends Base {}
/** @type {number} */
export const n = new Good({ a: "", b: [] }).value.b;
