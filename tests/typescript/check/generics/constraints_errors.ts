interface HasId { id: number }
function byId<T extends HasId>(xs: T[], id: number): T | undefined { return xs.find(x => x.id === id); }
byId([{ id: 1, n: "a" }], 1).n;
byId([{ n: "a" }], 1);
byId([{ id: "x" }], 1);
byId<{ id: 1; z: 2 }>([{ id: 1 }], 1);
function max<T extends number | string>(a: T, b: T): T { return a > b ? a : b; }
max(1, 2).foo;
max("a", 1);
max<string>("a", "b").foo;
max({}, 1);
function sum<T extends { [k: string]: number }>(o: T) { return Object.values(o).reduce((a, b) => a + b, 0); }
sum({ a: 1, b: "x" });
sum({ a: 1 }).foo;
