const k = "key"; const s = Symbol(); let v = "x";
class A { [k] = 1; [s]() { return 1; } ["lit"] = "a"; [1 + 1] = 2; [v] = 3; static [k] = "z"; [n: string]: unknown; }
const a = new A();
a.key.foo;
a[s]().foo;
a.lit.foo;
a.other.foo;
A.key.foo;
A.lit;
class B { [x: string]: number; a = 1; b = "x"; c() { } get d() { return 1; } static [x: string]: string; static e = 1; } B.any.foo;
new B().any.foo;
class C { readonly [i: number]: string; private [i: string]: string; }
new C()[0] = "a";
class D { "a-b" = 1; 5 = "x"; 'q'() { } }
new D()["a-b"].foo;
new D()[5].foo;
new D().a;
class F { "constructor"() { } "constructor"() { } }
class G { ["constructor"]() { return 1; } }
new G().constructor().foo;
