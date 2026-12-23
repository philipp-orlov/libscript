// @strict: true
declare const key: string;
enum Computed {
  [key] = 1,
  A = 2,
}
const value: Computed = Computed.A;
