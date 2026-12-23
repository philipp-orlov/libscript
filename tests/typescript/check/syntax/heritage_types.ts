interface A { a: 1 }
interface B { b: 1 }
interface C extends A | B { }
interface D extends A & B { }
interface E extends { a: 1 } { }
interface F extends A[] { }
interface G extends { }
interface H implements A { }
class I extends A, B { }
class J implements A extends I { }
class K extends I extends I { }
class L implements { }
class M extends { }
type N extends A = 1;
