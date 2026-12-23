let a: number; a.toFixed(); a = 1; a;
function f(c: boolean) { let x: string; if (c) x = "a"; return x.length; }
function g(c: boolean) { let x: string; if (c) x = "a"; else throw 1; return x.length; }
function h() { let x: number; for (const i of [1]) x = i; x; let y: number; do { y = 1; } while (y < 2); y; let z: number; while (true) { z = 1; break; } z; }
function i() { let x: number; try { x = 1; } catch { x; } x; let y: number; try { y = 1; } finally { y; } y; }
function j() { let x: string | undefined; x; let y: any; y; let z; z; let w: number; const u = () => w; w = 1; let v!: number; v; }
const k: number = l; const l = 1; m(); function m() { l; n; } let n = 1;
new C1(); class C1 { static s = C1.t; static t = 1; } class C2 extends C3 {} class C3 {}
let o = o + 1; { let p = p; } for (let q of q) {} const { r = r } = {} as any; function s(t = u, u = t) {}
