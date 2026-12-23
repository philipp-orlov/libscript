function f(x: unknown) {
  if (typeof x === "object") x.foo;
  if (typeof x === "object" && x) x.foo;
  if (typeof x === "function") x.foo;
  if (typeof x !== "string" && typeof x !== "number") x.foo; else x.foo;
  if (x) x.foo; else x.foo;
  if (x === null) x.foo; else x.foo;
  if (x === 1) x.foo;
  if (Array.isArray(x)) x[0].foo.bar;
  if (x instanceof Error) x.foo;
  if (x == null) return;
  x.foo;
}
function g(x: {}) { if (typeof x === "string") x.foo; if (typeof x === "object") x.foo; }
function h(x: any) { if (typeof x === "string") x.foo; if (x instanceof Date) x.foo; if (typeof x === "object") x.foo; if (Array.isArray(x)) x.foo; }
