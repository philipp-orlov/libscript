// @lib: es2015
[1].includes(1);
[1].flat();
[1].at(0);
"a".padStart(1);
"a".replaceAll("a", "b");
"a".at(0);
Object.entries({});
Object.values({});
Object.fromEntries([]);
Object.hasOwn({}, "a");
Promise.allSettled([]);
Promise.any([]);
Promise.resolve().finally(() => { });
new WeakRef({});
BigInt(1);
1n;
Symbol.asyncIterator;
async function* f() { } globalThis;
new Set().union(new Set());
[1].toSorted();
structuredClone(1);
console.log(1);
document;
new Error("x", { cause: 1 });
Array.fromAsync([]);
"a".matchAll(/a/g);
Atomics;
SharedArrayBuffer;
new AggregateError([]);
Iterator;
Reflect.ownKeys({});
new Proxy({}, {});
2 ** 3;
let x: Awaited<Promise<1>> = 2;
import("x");
for await (const y of []) { }
const { a, ...b } = { a: 1, c: 2 };
class K { #p = 1; static { } }
