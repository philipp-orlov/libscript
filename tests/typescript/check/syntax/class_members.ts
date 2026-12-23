class A {
  x: number
  y = 1, z = 2;
  function foo() {}
  const c = 1;
  get a() { return 1 }
  constructor() { this.x = 1 }
}
class { }
class B extends { }
class C extends A extends B {}
class D implements A extends B {}
