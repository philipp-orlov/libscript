function f(x: string | number) {
  const isStr = typeof x === "string";
  if (isStr) x.foo; else x.foo;
  let isNum = typeof x === "number";
  if (isNum) x.toFixed();
}
function g(x: string | number) { const s = typeof x === "string"; x = 1; if (s) x.foo; }
function h(o: { readonly a: string | null; b: string | null }) {
  const hasA = o.a !== null; const hasB = o.b !== null;
  if (hasA && hasB) { o.a.foo; o.b.foo; }
}
function i(x: { k: "a"; v: 1 } | { k: "b"; w: 2 }) { const { k } = x; const isA = k === "a"; if (isA) x.v.foo; else x.v; const both = isA && x.v === 1; if (both) x.v.foo; }
function j(x?: string) { const ok = !!x && x.length > 1; return ok ? x.foo : x.length; }
