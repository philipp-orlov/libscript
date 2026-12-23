// Literal types widen in mutable places and stay in const places.
const a = 1;
let b = a;
let c: 1 = a;
b = 2;
const s = "x" as const;
let t = s;
t = "y";
const obj = { k: "v", n: 1 };
obj.k = "other";
const kLiteral: "v" = obj.k;
const frozen = { k: "v", n: 1 } as const;
frozen.n = 2;
const frozenKey: "v" = frozen.k;
let u = Math.random() > 0.5 ? "left" : "right";
u = "up";
const w = Math.random() > 0.5 ? "left" : "right";
const bad: "left" = w;
function f() { return "lit"; }
const r: "lit" = f();
function g() { return Math.random() > 0.5 ? 1 : 2; }
let gr = g();
gr = 3;
