type A = { t: "a"; x: number } | { t: "b"; y: string } | { t: 3; z: boolean } | { t: null; w: 1 };
function f(v: A) {
  if (v.t === "a") { v.x; v.y; } else if (v.t === "b") { v.y; v.x; } else if (v.t === null) { v.w; } else { v.z; v.t.foo; }
  switch (v.t) { case "a": v.x; break; case "b": v.x; break; default: v.x; }
  if (v.t) { v.w; }
  const { t } = v; if (t === "a") { v.x; }
  if (typeof v.t === "string") { v.x; v.z; }
}
type R = { ok: true; val: string } | { ok: false; err: Error };
function g(r: R) { if (r.ok) { r.val; r.err; } else { r.err.message; r.val; } if (!r.ok) return; r.val.foo; }
function h({ ok, ...rest }: R) { if (ok) { rest.val; } }
function i({ t, p }: { t: "n"; p: number } | { t: "s"; p: string }) { if (t === "n") { p.toFixed(); p.length; } else p.length; }
type E = { err: Error; data?: undefined } | { err?: undefined; data: string };
function j(e: E) { if (e.err) { e.data.length; } else { e.data.length; } if (e.data !== undefined) e.err.message; }
