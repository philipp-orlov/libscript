// @experimentalDecorators: true
// @emitDecoratorMetadata: true
// @useDefineForClassFields: true
function dec(t: any, k: string) { }
class A { @dec x: string = 1; @dec y: Foo; @dec z: B; constructor(public p: number) { } q = this.p; r = this.s; s = 1; }
class B { }
class C extends A { x: string; declare y; z = new B(); }
import type { T } from "./t";
class D { @dec t: T; }
