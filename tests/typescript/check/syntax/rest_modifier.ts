class K {
  static static y = 1;
  constructor(...public z: any[]) {}
}
function f(...) {}
function g(, a) {}
function h(a,, b) {}
function i(a = ) {}
f(,);
g(1,,2);
