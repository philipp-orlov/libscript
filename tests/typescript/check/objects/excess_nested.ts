interface O { a: { b: number; c?: { d: 1 } }; e?: string[]; f?: { [k: string]: { g: 1 } } }
const a: O = { a: { b: 1, x: 2 } };
const b: O = { a: { b: 1, c: { d: 1, y: 1 } }, z: 1 };
const c: O = { a: { b: 1 }, f: { k: { g: 1, h: 2 } } };
const d: O[] = [{ a: { b: 1 }, q: 1 }];
const e: { p: O } | { q: 1 } = { p: { a: { b: 1, w: 1 } } };
function f(x: O) { } f({ a: { b: 1 }, r: 1 });
f({ ...a, r: 1 });
f(({ a: { b: 1 }, r: 1 }));
f({ a: { b: 1 }, r: 1 } as O);
const g: O = Math.random() ? { a: { b: 1 }, s: 1 } : { a: { b: 1 } };
const h = (): O => ({ a: { b: 1 }, t: 1 });
const i: O & { u: 1 } = { a: { b: 1 }, u: 1, v: 1 };
