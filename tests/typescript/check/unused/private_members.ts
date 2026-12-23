// @noUnusedLocals: true
export class A { private a = 1; private b = 1; private c() { } private d() { this.d(); } private e; private readonly f = 1; #g = 1; #h() { } static #i = 1; private static j = 1; private get k() { return 1; } private set l(x: 1) { } private accessor m = 1; private n?: 1; constructor(private o: 1, private p: 2, protected q: 3) { this.b; p; } use() { this["a"]; this.e = 1; this.n++; this.#g = 1; } }
export class B { private x = 1; f(o: B) { return o.x; } private y = 1; g({ y }: B) { } private z = 1; h() { const { z } = this; return z; } }
export abstract class C { private a() { } private constructor(); private constructor(x?: 1) { } declare private d: 1; private override; }
