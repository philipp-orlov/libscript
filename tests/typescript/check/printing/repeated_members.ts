// @filename: a.ts
declare function g<T>(o: { t: T;
u: string }): void;
g({ t: { k: 1, b: 2, k: 3 } });
g({ t: { k: '', b: 1, k: [1] } });
g({ t: { ['k']: '', b: 1, "k": 1 } });
g({ t: { a: 1, k: '', b: 2, k: 1, k() {} } });
g({ t: { k: 1, get k() { return '' } } });
g({ t: { get k() { return '' }, set k(v) {} } });
g({ t: { get k() { return '' }, get k() { return 1 } } })
