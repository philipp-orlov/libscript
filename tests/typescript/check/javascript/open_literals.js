// @checkJs: true
// @noImplicitAny: false
const a = { x: 1 }; a.y; a.y = 1; a["z"]; a["z"] = 1; a[1]; const s = "q"; a[s]; a.y.foo;
const b = {}; b.x = 1; b.y; b.x.foo; b[0];
const c = { ...a, z: 1 }; c.foo;
const { q, r } = a; const { u = 1 } = a;
let o = { a: { b: 1 } }; o.a.c; o.b.c;
/** @param {{a: number}} p */ function f(p) { p.b; } f({ a: 1, b: 2 }); f({}); f(b); f(a);
const arr = [{ a: 1 }, { b: 2 }]; arr[0].c; arr[0].a.foo; arr[0].b;
/** @type {{a: number, b: string}} */ let t = a; t = { a: 1 }; t = b;
function g() { return { a: 1 }; } g().b; g().a.foo;
const u1 = Math.random() ? { a: 1 } : { b: 1 }; u1.a; u1.c;
const u2 = Math.random() ? { a: 1 } : 1; u2.a; u2.c;
class C { p = { a: 1 }; } new C().p.b; new C().q;
const as = Object.assign({}, a); as.foo; const fz = Object.freeze({ a: 1 }); fz.b;
const cc = /** @type {const} */ ({ a: 1 }); cc.b; ({ a: 1 }).b; 
a.y.z.w; for (const k in a) a[k]; a.toString().foo;
