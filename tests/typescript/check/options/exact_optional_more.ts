// @exactOptionalPropertyTypes: true
interface A { a?: number; b?: number | undefined; readonly c?: string }
const x: A = { a: undefined };
const y: A = { b: undefined };
x.a = undefined;
x.b = undefined;
x.a.foo;
delete x.a;
const z: Required<A> = { a: 1, b: undefined, c: "x" };
z.b.foo;
const p: Partial<{ q: string }> = { q: undefined };
function f(o: { a?: number }) { }
f(x);
f(y);
f({ a: Math.random() ? 1 : undefined });
declare const u: { a: number | undefined };
f(u);
const s: A = { ...x, a: x.a };
const t: [number?] = [undefined];
class K { a?: string = undefined; m() { this.a = undefined; } }
if ("a" in x) x.a.foo;
const w: { a?: number } = Math.random() ? { a: 1 } : {};
