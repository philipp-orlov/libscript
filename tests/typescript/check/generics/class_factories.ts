interface Ctor<T, A extends unknown[] = []> { new(...a: A): T }
function create<T, A extends unknown[]>(c: Ctor<T, A>, ...a: A): T { return new c(...a); }
class P { constructor(public x: number, public y?: string) { } }
create(P, 1).x.foo;
create(P);
create(P, "a");
create(P, 1, "a", 2);
create(Date).foo;
abstract class Q { }
create(Q);
class R { private constructor() { } }
create(R);
function make<T>(c: new () => T): T { return new c(1); }
make(P);
make(Map).set(1, 1).foo;
