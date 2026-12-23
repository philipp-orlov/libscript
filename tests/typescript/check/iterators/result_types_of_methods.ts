interface OwnIterator {
    next(): IteratorYieldResult<string>;
    return(): IteratorReturnResult<number>;
}
declare const it: { [Symbol.iterator](): OwnIterator };
for (const x of it) { const n: number = x; }
interface NoEnd { next(): IteratorYieldResult<string>; }
declare const noEnd: { [Symbol.iterator](): NoEnd };
function* g() { const r = yield* noEnd; r.foo; }
