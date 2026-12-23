interface O { a?: string; b?: { c?: number }; d?(): void; e: string | undefined }
declare let o: O;
o = {};
o = { e: undefined, a: undefined };
o.a.length;
o.b.c;
o.b?.c.toFixed();
o.d();
o.d?.();
const a: string = o.a;
const { b: { c } } = o;
const { b: { c: c2 } = {} } = o; c2.toFixed();
const { a: a2 = "x" } = o; a2.foo;
const r: Required<O> = o;
const p: O = { e: "x", b: { c: "1" } };
function f({ a = 1, e }: O) { a.foo; e.foo; }
declare const x: { a: string }; const y: { a?: number } = x;
const z: { a: string } = {} as { a?: string };
