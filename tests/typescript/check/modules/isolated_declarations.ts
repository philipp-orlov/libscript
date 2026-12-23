// @isolatedDeclarations: true
// @declaration: true
export const a = 1;
export const b = [1, 2];
export const c = { x: 1, y: "s", z: [1], m() { return 1; } };
export function f(x: number) { return x; }
export function g(x = 1): number { return x; }
export const h = (x: number) => x;
export class C {
  p = 1; q = f(1);
  m() { return 1; }
  get g() { return 1; }
  private r = f(2);
  constructor(x = f(1)) {}
  static s = Symbol();
}
export let d = f(1);
export default f(1);
export const [i, j] = [1, 2];
export { k };
const k = f(1);
export enum E { A = 1, B = "x".length }
export function ns() {}
ns.prop = 1;
export const t = `x${a}`; export const u = "a" + "b"; export const v = -1; export const w = new Map();
export const x: number = f(1); export const y = f(1) as number; export const n = null; export const o = { ...c };
const hidden = f(1);
