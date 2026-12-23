function f() { let x: string | number = 1; while (Math.random() > 0.5) { x.toFixed(); x = "s"; } x.length; }
function g() { let x: string | number | null = null; for (const i of [1, 2]) { if (x !== null) { x.length; } x = i; } x.foo; }
function h() { let n = null; for (const i of [1]) { if (n) n.foo; n = i; } let a; for (;;) { a = a ? a + 1 : 1; if (a > 3) break; } a.foo; }
function i() { let cur: { next?: any; v: number } | undefined = { v: 1 }; while (cur) { cur = cur.next; } cur.v; }
function j() { let x = ""; for (let i = 0; i < 1; i++) { const y = x + z; const z = y; x = z; } }
interface Node1 { parent: Node1 | null; k: "a" | "b" }
function k(n: Node1 | null) { while (n && n.k === "a") n = n.parent; n.k; const kk: "a" = n!.k; }
for (var v = 0; v < 1; v++) { } v.foo; for (const c = 0; c < 1; c++) {} for (let i = 0, j = ""; i < j; i++) {}
for (const k in { a: 1 }) { k.foo; ({ a: 1 })[k]; }
for (const k in 1) {}
for (const k in null) {}
for (const x of 1) {}
for (const x of { a: 1 }) {}
