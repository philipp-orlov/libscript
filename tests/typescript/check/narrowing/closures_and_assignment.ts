function f(x: string | null) { if (!x) return; [1].map(() => x.length); const g = () => x.length; function h() { return x.length; } }
function f2(x: string | null) { if (!x) return; [1].map(() => x.length); x = null; }
function f3() { let x: string | number = "a"; x.length; x = 1; x.length; x = Math.random() > 0.5 ? "s" : 2; x.length; }
let y: string | undefined = undefined; y.length; function setY() { y = "a"; } setY(); y; if (y) y.length;
const c: string | number = "s" as string | number; if (typeof c === "string") { () => c.length; } () => c.length;
let z: unknown = 1; z.toFixed(); z = "a"; z.length;
let u: any = "s"; u = 1; u.foo;
function f4(o: { p?: string }) { if (o.p) { o.p.length; o = { p: undefined }; o.p.length; } if (o["p"]) o["p"].length; const k = "p" as const; if (o[k]) o[k].length; }
function f5(a: (string | null)[], i: number) { if (a[0]) a[0].length; if (a[i]) a[i].length; if (a[i + 1]) a[i + 1].length; }
function f6(x: string | number) { x = x; x.length; let q = x; if (typeof q === "string") x.length; }
let destr: string | number; ({ destr } = { destr: 1 }); destr.length; [destr] = ["a"]; destr.toFixed();
