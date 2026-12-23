declare function all<T extends readonly unknown[] | []>(xs: T): { -readonly [K in keyof T]: Awaited<T[K]> };
const r = all([Promise.resolve(1), "s", Promise.resolve(true)]);
r[0].foo;
r[1].foo;
r[2].foo;
r[3];
declare function zip<T extends unknown[][]>(...xs: T): { [K in keyof T]: T[K] extends (infer U)[] ? U : never }[];
zip([1], ["a"])[0][1].foo;
declare function entries<T extends object>(o: T): { [K in keyof T]: [K, T[K]] }[keyof T][];
for (const [k, v] of entries({ a: 1, b: "s" })) { k.foo; v.foo; if (k === "a") v.toFixed(); }
declare function inverse<T extends Record<string, string>>(o: T): { [K in keyof T as T[K]]: K };
inverse({ a: "x", b: "y" } as const).x.foo;
inverse({ a: "x" } as const).z;
