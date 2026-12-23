function f(readonly this: 1, a: 2) { }
function g(@dec this: 1) { }
declare const dec: any;
class A { m(public this: A) { } n(  private   this: A) { } }
type T = (readonly this: 1) => void;
function h(
  public this: any) { }
