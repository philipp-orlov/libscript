type Shape = { k: "c"; r: number } | { k: "s"; a: number } | { k: "t"; b: number; h: number };
function never(x: never): never { throw x; }
function f(s: Shape) { switch (s.k) { case "c": return s.r; case "s": return s.a; default: return never(s); } }
function g(s: Shape) { if (s.k === "c") return 1; if (s.k === "s") return 2; if (s.k === "t") return 3; s.foo; return never(s); }
function h(s: Shape): number { const m = { c: (s: { r: number }) => s.r, s: () => 1 }; return m[s.k](s as never); }
function i(x: string | number) { if (typeof x === "string") return; if (typeof x === "number") return; x.foo; const y: string = x; }
function j(s: Shape) { if (s.k === "z") s.foo; if (s.k !== "c" && s.k !== "s" && s.k !== "t") s.k; }
