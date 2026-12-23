interface Node1 { next: Node1 | null; v: string | number }
function f(n: Node1 | null) { while (n) { n.next.v; if (typeof n.v === "string") { n.v.foo; } n = n.next; } n.v; }
function g() { let x: string | number | undefined; for (let i = 0; i < 3; i++) { x.foo; x = i ? "a" : 1; x.foo; } x.foo; }
function h(x: string | null) { do { x = x && x.slice(1); } while (x); x.foo; }
function i(x: string | number) { x = 1; x.foo; const f = () => x.foo; x = "a"; x.foo; }
function j(x: unknown) { x = "a"; x.foo; let y: unknown = 1; y.foo; let z: {} = 1; z.foo; let a: any = 1; a.foo.bar; let b: string | undefined = "x"; b.foo; b = undefined; b.foo; }
function k(x?: string) { x ??= "a"; x.foo; let y: string | null = null as string | null; y ||= "b"; y.foo; let z = null as { a: 1 } | null; z &&= { a: 1 }; z.a; }
