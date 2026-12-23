// A class is not declared yet where its member names are computed.
class A {
    static readonly p1 = Symbol(); static readonly p2 = Symbol();
    static readonly [A.p1] = 0;
    static [A.p2]() { return 0 };
}
class B {
    static readonly p1 = Symbol(); static readonly p2 = Symbol();
    static [B.p2]() { return 0 };
    [B.p1]() { }
}
class C { static readonly p: unique symbol = Symbol(); static [C.p] = 0; }
