function f() { const a = []; a.push(1); a.push("s"); const n: null = a; return a; }
function g() { let a = []; a[0] = 1; const n: null = a; a = []; a; a.push(true); return a; }
function h() { const a = []; return a; } function i() { const a = []; const g = () => a; a.push(1); }
function j() { let x; x = 1; const a: null = x; x = "s"; const b: null = x; if (f()) x = true; const c: null = x; return x; }
function k() { let x = null; x = 1; x.foo; let y = undefined; y = "s"; y.foo; let z; z.foo; }
function l(c: boolean) { let x; if (c) x = 1; const n: null = x; x.toFixed(); }
let top = [];
top.push({ a: 1 });
top[0].b;
function m() { const a = []; for (let i = 0; i < 3; i++) a.push(i); a.forEach(x => x.length); a.length = 0; a.foo; }
export let exported; exported = 1; exported.foo; export const ea = []; ea.push(1);
