type AbstractCtor<T> = abstract new (...args: any[]) => T;
function create<T>(c: new () => T): T { return new c(); }
function inst<T>(c: AbstractCtor<T>, x: unknown): x is T { return x instanceof c; }
abstract class A { x = 1; abstract f(): void }
class B extends A { f() {} y = "s" }
create(B).y.foo;
create(A);
create(Date).getTime().foo;
create(class { constructor(q: number) {} });
declare const u: unknown;
if (inst(A, u)) u.x.foo;
new (null! as AbstractCtor<A>)();
type I = InstanceType<typeof A>;
const i: I = new B();
i.y;
type CP = ConstructorParameters<typeof Error>;
const cp: CP = [1];
