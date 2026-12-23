function f<T, U extends T, V extends { a: number }>(t: T, u: U, v: V) {
  t = u;
  u = t;
  t.toString();
  v.a = 2;
  v = { a: 1 };
  t === u;
  if (t) t.foo;
  const w: { a: number } = v;
  const x: T | U = Math.random() ? t : u;
  t + 1;
  v.b;
  const y: unknown = t;
  const z: object = v;
  const q: object = t;
  for (const e of t) {}
  t();
  new t();
  t[0];
  ({ ...t, ...v }).a.foo;
}
function g<T extends string | number | undefined>(x: T) {
  if (typeof x === "string") return x.length;
  if (x === undefined) return x.foo;
  return x.toFixed();
}
function h<T extends (...a: any[]) => any>(fn: T, ...args: Parameters<T>): ReturnType<T> {
  const r = fn(...args);
  const s: ReturnType<T> = 1;
  return r;
}
h((a: number, b: string) => a, 1, 2);
