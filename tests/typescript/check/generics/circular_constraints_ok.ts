interface Comparable<T> { compareTo(o: T): number }
function max<T extends Comparable<T>>(a: T, b: T): T { return a.compareTo(b) > 0 ? a : b; }
class Ver implements Comparable<Ver> { n = 1; compareTo(o: Ver) { return this.n - o.n; } }
max(new Ver(), new Ver()).n.foo;
max(1, 2);
max(new Ver(), { n: 1 });
type Json = { [k: string]: Json } | Json[] | string | number | null;
function visit<T extends Json>(j: T): T { return j; }
visit({ a: [1, "s", null] }).a.foo;
visit({ a: undefined });
visit([() => 1]);
