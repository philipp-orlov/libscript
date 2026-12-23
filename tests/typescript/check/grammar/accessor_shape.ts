class A {
  get a(x: number) { return 1; }
  set b() { }
  set c(x: number, y: number) { }
  set d(...x: number[]) { }
  set e(x?: number) { }
  set f(x: number): void { }
  get g<T>() { return 1; }
  set h(x: number = 1) { }
  get i(this: A) { return 1; }
}
