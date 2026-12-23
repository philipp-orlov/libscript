let a: number[] = [1] as readonly number[];
let b: readonly number[] = [1]; let c: ReadonlyArray<string> = b;
a = b;
let d: Array<Array<number>> = [["a"]];
let e: { x: number }[] = [{ x: 1 }, { x: "s" }, { y: 1 }];
declare let f: { x: string }[]; e = f;
declare let g: Map<string, { v: number }>; let h: Map<string, { v: string }> = g;
let i: Iterable<number> = ["a"]; i = "abc"; i = new Set([1]); i = {};
let j: Set<number> = new Set<string>();
let k: ReadonlyMap<string, number> = new Map<string, boolean>();
function t<T>(x: T[], y: readonly T[]) { x = y; y = x; }
let l: [number[], string[]] = [["a"], ["b"]];
let m: ArrayLike<string> = [1]; let n: { length: string } = [];
let o: number[] = "abc"; let p: number[] = { length: 0 };
let q: Promise<string> = Promise.resolve(1); let r: PromiseLike<number> = Promise.resolve("s");
