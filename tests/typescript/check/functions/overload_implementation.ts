function a(x: string): void;
function a(x: number, y: string): void;
function a(x: string) {}
function b(x: string): string;
function b(x: number): string { return ""; }
class C {
  m(x: string): void;
  m(x: number): void;
  m(x: string | number) {}
  n(x: string): void;
  o(x: string): void;
  o2(x: any) {}
  constructor(a: string);
  constructor(a: number);
  constructor(a: any) {}
  static s(x: string): void;
  s(x: any) {}
  private p(): void;
  public p(x?: any) {}
  q?(): void;
  q(x: any): void;
  q(x?: any) {}
}
new C(true);
new C("a").m(true);
declare function d(): void;
function d() {}
