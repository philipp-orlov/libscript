interface A { a: number; b: number; c: number; d: number; e: number; f: number }
const x1: A = {};
const x2: A = { a: 1 };
const x3: A = { a: 1, b: 1, c: 1, d: 1 };
const x4: A = { a: 1, b: 1, c: 1, d: 1, e: 1 };
interface B { m(): void; n: { o: { p: string } } }
const y1: B = { m() {}, n: { o: {} } };
const y2: B = { m() {}, n: { o: { p: 1 } } };
const src = { m() {}, n: { o: { p: 1 } } };
const y3: B = src;
const src2 = { m: 1, n: { o: { p: "" } } };
const y4: B = src2;
const arr: string[] = {};
const fn: () => void = {};
const pr: Promise<number> = {};
const src3: { a?: number } = {};
const z: { a: number } = src3;
