function a(x?: number, y: string) {}
function b(...rest: number[], last: string) {}
function c(x?: number = 1) {}
function d(...rest?: number[]) {}
function e(...rest: number[] = []) {}
function f(public x: number) {}
function g({ x }?: { x: number }) {}
function h(x: number, x: string) {}
class K {
  constructor(private x?, readonly y = 1, public ...z: any[]) {}
  m(private p: number) {}
  set v(a, b) {}
  get w(q) { return 1; }
  set u() {}
  set t(x?: number) {}
  set s(...x: number[]) {}
  set r(x: number): void {}
}
declare function i(x?: number, ...y: string[]): void;
i(); i(1, "a");
