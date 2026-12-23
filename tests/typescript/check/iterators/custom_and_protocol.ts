class R implements Iterable<number> {
  [Symbol.iterator]() { return { next: () => ({ done: false, value: "x" }) }; }
}
class S implements Iterator<number> {
  next() { return { done: true as const, value: undefined }; }
}
for (const x of new S()) { }
for (const x of { [Symbol.iterator]() { return 1; } }) { }
for (const x of { [Symbol.iterator]() { return { next() { return 1; } }; } }) { }
for (const x of { [Symbol.iterator]() { return { next: 1 }; } }) { }
for (const x of { [Symbol.iterator]: 1 }) { }
declare const it: Iterator<string>;
const r = it.next();
r.value.foo;
if (r.done) r.value.foo;
else r.value.foo;
[...it];
declare const itit: IterableIterator<string>;
[...itit].foo;
new Set(itit).foo;
Array.from(itit, x => x.foo);
const m = Iterator.from([1, 2]).map(x => x.foo);
