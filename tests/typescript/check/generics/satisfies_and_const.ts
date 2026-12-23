const a = { x: 1, y: "a" } satisfies Record<string, string | number>;
a.x.foo; a.y.foo; a.z;
const b = { x: 1 } satisfies { x: string };
const c = ["a", "b"] satisfies string[];
c[0].foo;
const d = ["a", 1] satisfies [string, number];
d.foo;
const e = ((x) => x.foo) satisfies (x: string) => void;
const f = { k: "a" } satisfies { k: "a" | "b" };
f.k.foo;
const g = { k: "a", z: 1 } satisfies { k: string };
function h<const T>(x: T): T { return x; }
h({ a: [1, "x"] }).foo;
h([1, 2]).foo;
function i<const T extends string[]>(x: T): T { return x; }
i(["a"]).foo;
function j<const T extends readonly string[]>(x: T): T { return x; }
j(["a", "b"]).foo;
j(["a", 1]);
const k = 1 satisfies string;
let l = "a" satisfies "a" | "b";
l.foo; l = "b"; l = "c";
