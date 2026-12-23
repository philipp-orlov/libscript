interface Cmp<T extends Cmp<T>> { compare(o: T): number }
class N implements Cmp<N> { constructor(private v: number) { } compare(o: N) { return this.v - o.v; } }
class M implements Cmp<N> { compare(o: string) { return 1; } }
class O implements Cmp<Date> { compare(o: Date) { return 1; } }
function maxOf<T extends Cmp<T>>(xs: T[]): T { return xs.reduce((a, b) => (a.compare(b) > 0 ? a : b)); }
maxOf([new N(1)]).foo;
maxOf([1, 2]);
abstract class Base<S extends Base<S>> { abstract clone(): S; twice(): [S, S] { return [this.clone(), this]; } }
class D extends Base<D> { clone() { return new D(); } z = 1; }
new D().twice()[0].z.foo;
class E extends Base<D> { clone() { return new E(); } }
