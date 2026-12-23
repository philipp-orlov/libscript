// @strict: true
// The target has variadic elements and no rest element, and fewer elements than the source.
function shorter<T extends unknown[], U extends unknown[]>(t: T, u: U, a: string, b: number) {
  const one: [...T, ...U] = [a, b, ...t, ...u];
  const two: [...T, ...U] = [...t, ...u, ...t, ...u, a];
  const three: [string, ...T] = [a, b, ...t, ...u];
  const four: [...T, number] = [...t, ...u, b];
  return [one, two, three, four] as const;
}
type Same<T extends unknown[]> = [T[0], T[0], T[0], ...T] extends [...T] ? 1 : 2;
const same: Same<[1, 1]> = 1;
