type T = { a?: { kind: "x"; v: 1 } | { kind: "y"; w: 2 } };
function f(t: T | undefined, s?: string) {
  if (t?.a?.kind === "x") { t.a.v.foo; t.foo; }
  else { t.a; }
  if (t?.a) t.a.kind.foo;
  if (t?.a !== undefined) t.a.v;
  if (s?.length) s.foo;
  if (s?.length === 0) s.foo; else s.length;
  if (s?.length !== undefined) s.foo;
  if (typeof t?.a === "object") t.a.kind.foo;
  if (!t?.a) return;
  t.a.kind.foo;
  if (s?.startsWith("a")) s.foo;
  if (s?.length == null) s.length;
  (t?.a.kind === "x" && t.a).v;
}
