type Ctor<T = {}> = new (...args: any[]) => T;
function Timed<B extends Ctor>(Base: B) { return class extends Base { stamp = Date.now(); touch() { this.stamp = "x"; } }; }
function Named<B extends Ctor<{ id: number }>>(Base: B) { return class Named extends Base { name = "n" + this.id; }; }
class User { id = 1; constructor(public email: string) {} }
class TU extends Timed(Named(User)) { all() { return this.stamp + this.name.length + this.email.length + this.zip; } }
const t = new TU("a");
t.stamp.toFixed(); t.name.toFixed(); t.id.length; t.email.length; TU.foo;
Named(class { });
Named(class { id = "s"; });
function BadMixin<B extends new (x: number) => {}>(Base: B) { return class extends Base {}; }
function BadMixin2<B extends Ctor>(Base: B) { return class extends Base { constructor(x: number) { super(); } }; }
function BadMixin3<B extends { a: 1 }>(Base: B) { return class extends Base {}; }
const M = Timed(User); let m: InstanceType<typeof M> = new M("x"); m = new User("x");
abstract class Abs { abstract f(): void; } Timed(Abs);
