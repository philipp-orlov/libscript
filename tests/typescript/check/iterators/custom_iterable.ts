class NumRange {
  constructor(private lo: number, private hi: number) {}
  [Symbol.iterator](): Iterator<number> {
    let i = this.lo; const hi = this.hi;
    return { next: () => i < hi ? { value: i++, done: false } : { value: undefined, done: true } };
  }
}
for (const x of new NumRange(1, 2)) x.foo;
const arr: string[] = [...new NumRange(1, 2)];
Math.max(...new NumRange(1, 2));
const bad1 = { [Symbol.iterator]() { return 1; } }; for (const x of bad1) {}
const bad2 = { [Symbol.iterator]() { return { next() { return 1; } }; } }; for (const x of bad2) {}
const bad3 = { [Symbol.iterator]() { return {}; } }; [...bad3];
const bad4 = { [Symbol.iterator]: 1 }; const [z] = bad4;
declare const opt: Iterable<number> | undefined; for (const x of opt) {} [...opt];
declare const u: string[] | Set<number>; for (const x of u) x.foo;
new Set(1); new Map([1]); Array.from(new NumRange(0, 1)).foo;
for (const x of "abc") x.foo; for (const x of { length: 1 }) {}
const it = [1, 2][Symbol.iterator]();
it.next().value.foo;
const r = it.next();
if (!r.done) r.value.foo;
else r.value.foo;
class It extends Iterator<number> { next() { return { done: false, value: "s" }; } }
