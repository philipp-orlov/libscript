declare function dec(...a: any[]): any;
@dec
function f() {}
@dec
const x = 1;
@dec interface I {}
@dec enum E {}
@dec type T = 1;
class A {
  @dec constructor() {}
  @dec
}
