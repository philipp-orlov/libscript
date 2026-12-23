interface Chain<T> { map<U>(f: (x: T) => U): Chain<U>; value(): T; tap(f: (this: this, x: T) => void): this }
declare const c: Chain<number>;
c.map(x => x + "").map(x => x.length).value().foo;
c.tap(function (x) { this.value().foo; x.foo; }).value().foo;
abstract class Repo<T, Self extends Repo<T, Self>> { abstract self(): Self; find(): T { throw 1; } }
class UserRepo extends Repo<{ id: number }, UserRepo> { self() { return this; } byId() { return this.find().id; } }
new UserRepo().self().byId().foo;
class Bad extends Repo<string, UserRepo> { self() { return this; } }
class Node1<T extends Node1<T>> { next?: T }
class N2 extends Node1<N2> { v = 1 }
new N2().next?.next?.v.foo;
