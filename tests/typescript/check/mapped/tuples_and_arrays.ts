type Box<T> = { [K in keyof T]: { v: T[K] } };
declare const a: Box<[1, "a"]>; a[1].v.foo; a[2]; a.length.foo;
declare const b: Box<string[]>; b[0].v.foo; b.map(x => x.foo);
declare const c: Box<readonly [x: 1, y?: 2]>; c[1].v; c.foo;
declare const d: Box<[1, ...string[]]>; d[5].v.foo; d.foo;
type Bad = { [K in keyof [1, 2]]: 1 }; declare const e: Bad; e.foo; e[0].foo; e.length.foo;
function all<T extends unknown[]>(...x: { [K in keyof T]: () => T[K] }): T { return null!; }
all(() => 1, () => "a").foo; all(1);
declare const f: Box<string>; f.foo; declare const g: Box<any>; g.foo.bar;
declare const h: Box<string[] | { p: 1 }>; h.foo;
