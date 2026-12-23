interface A {
  a: string,
  b: number
  c(): void;
  d() { return 1; }
  e = 1;
  public f: string;
  static g: string;
  get h(): string;
  "i-j"?: 1;
  readonly [k: string]: unknown;
  new (): A
  <T>(x: T): T
}
interface B { a: 1; } interface C { } ;
