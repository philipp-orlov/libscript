class A { get constructor() { return 1; } }
class B { *constructor() { } }
class C { async constructor() { } }
class D { constructor() { } constructor() { } }
class E { "constructor"() { } "constructor"() { } }
class F { constructor(); constructor(x?: number) { } }
class G { constructor(): void { } }
class H { constructor<T>(x: T) { } }
class I { static constructor() { } }
class J { constructor(private readonly x = 1, protected y?: string, public z) { } }
class K { constructor(private x: number); constructor(private x: any) { } }
class L { m(private x: number) { } }
class M { constructor(private ...x: number[]) { } }
class N { constructor(private { a }: { a: 1 }) { } }
