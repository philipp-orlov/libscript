interface A {
  [a, b]: string;
  [a: string, b: string]: string;
  [a?: string]: string;
  [...a: string[]]: string;
  [a: string = "a"]: string;
  [public a: string]: string;
  [a: string]?: string;
  static [a: string]: string;
}
