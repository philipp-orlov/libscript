function is<T>(g: (x: unknown) => x is T, x: unknown): T { if (g(x)) return x; throw 1; }
const isS = (x: unknown): x is string => typeof x === "string";
is(isS, 1).foo;
is(x => typeof x === "number", 1).foo;
function hasKey<K extends string>(o: object, k: K): o is Record<K, unknown> { return k in o; }
declare const o: object;
if (hasKey(o, "a")) { o.a.foo; o.b; }
if (hasKey(o, "a") && hasKey(o, "b")) o.b.foo;
function arr<T>(x: T | T[]): T[] { return Array.isArray(x) ? x : [x]; }
arr(1).foo; arr([1]).foo; arr([[1]]).foo;
function notNull<T>(x: T): x is NonNullable<T> { return x != null; }
[1, null].filter(notNull)[0].foo;
