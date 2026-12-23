let a: string, b: number, r: number[], o: { p: string };
[a, b] = ["x", 1];
[a, b] = [1, "x"];
[a, b] = [b, a];
({ a, b } = { a: "x", b: "y" });
({ a: b, b: a } = { a: 1, b: "x" });
[b, ...r] = [1, 2, 3];
[b, ...r] = [1, "x"];
({ p: o.p } = { p: 1 });
({ q: a } = { p: "x" });
[a = 1] = ["x"];
({ a = 1 } = { a: "x" });
for ([a, b] of [["x", 1] as const]) { }
for ({ a } of [{ a: 1 }]) { }
[1] = [1];
[a.length] = [1];
const c = [a, b] = ["x", 1];
c.foo;
