declare const o: { [k: string]: string | undefined };
declare const k: string;
declare let m: string;
declare const t: [string | null, 1];
declare const i: 0 | 1;
if (o.a) o.a.foo;
if (o["a"]) o.a.foo;
if (o[k]) o[k].foo;
if (o[m]) o[m].foo;
if (t[0]) t[0].foo;
if (o.a && o.b) { o.a = undefined; o.a.length; o.b.foo; }
if (typeof o[k] === "string") { m = "x"; o[k].foo; }
declare const n: { a: { b: string | null } }; if (n.a.b) { n.a.b.foo; n.a = { b: null }; n.a.b.foo; }
function f(xs: (string | null)[], j: number) { if (xs[j] !== null) { xs[j].foo; j++; xs[j].foo; } if (xs[0]) xs[0].foo; }
declare const arr: { v?: string }[]; if (arr[0].v) arr[0].v.foo; arr[1].v.foo;
