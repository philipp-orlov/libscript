declare function pluck<T, K extends keyof T>(xs: T[], k: K): T[K][];
pluck([{ a: 1, b: "x" }], "a").foo;
pluck([{ a: 1, b: "x" }], "c");
pluck([{ a: 1 }, { b: "x" }], "a").foo;
declare function pick<T, K extends keyof T>(o: T, ...ks: K[]): Pick<T, K>;
pick({ a: 1, b: 2, c: 3 }, "a", "b").c;
pick({ a: 1 }, "z");
declare function set<T extends object, K extends keyof T>(o: T, k: K, v: T[K]): void;
set({ a: 1 }, "a", "x");
set({ a: 1 as string | number }, "a", "x");
function own<T extends object>(o: T) { for (const k in o) { o[k].foo; const s: string = k; const n: number = o[k]; } }
