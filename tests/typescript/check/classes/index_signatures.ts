class A { [k: string]: number; a = 1; b = "s"; m() {} static [k: string]: string; static s = 1; static ok = "x"; }
new A().zzz.toFixed(); A.zzz.length; A.zzz.foo; new A().x = "s";
class B { [i: number]: string; 0 = "a"; 1 = 1; readonly [s: symbol]: boolean; }
new B()[5].length; new B()[5].foo; new B()["x"]; new B()[Symbol.iterator] = true;
class C extends A { c = true; }
class D { readonly [k: string]: number; constructor() { this.x = 1; this["y"] = 2; } }
class E { private [k: string]: number; static readonly [k: number]: 1; [k?: string]: 1; [k: string] }
