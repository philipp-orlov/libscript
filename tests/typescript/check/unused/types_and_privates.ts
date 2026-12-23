// @noUnusedLocals: true
// @noUnusedParameters: true
import type { A } from "./types_none";
export class K<T, U> {
  private a = 1;
  private b = 2;
  #c = 1;
  #d() { }
  private static e = 1;
  private get f() { return 1; }
  private set f(v) { }
  constructor(private g: number, readonly h: number, i: number) { this.b++; }
  m(x: T): void { this.#c = 2; }
  declare private j: number;
}
export type L<T, U> = T;
export type M<T> = T extends (infer V)[] ? 1 : 2;
export type N = { [K in "a"]: 1 };
export function o<T, U extends T>(x: T): T { return x; }
type P = 1;
interface Q<T> { }
enum R { a }
namespace S { export const x = 1; const y = 1; }
