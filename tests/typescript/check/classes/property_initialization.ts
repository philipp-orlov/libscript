class A {
  a: number;
  b?: number;
  c!: number;
  d: number | undefined;
  e: any;
  static f: number;
  g: string;
  h: number;
  i: unknown;
  #j: number;
  "k-l": number;
  [1]: number;
  constructor(x: boolean) { this.g = "a"; if (x) { this.h = 1; } this.#j; this.m; }
  m: number;
}
class B { x: number; constructor() { this.x = 1; return; } }
class C { x: number; y = this.x; constructor() { this.x.toFixed(); this.x = 1; } }
class D { x: number; constructor(f: boolean) { if (f) return; this.x = 1; } }
class E { x: number; constructor(f: boolean) { if (f) throw 1; else this.x = 1; } }
class F { x: number; init() { this.x = 1; } constructor() { this.init(); } }
class G<T> { t: T; u: T | undefined; constructor() {} }
class H { z = this.w; w = 1; static p = H.q; static q = 1; v = this.p2; constructor(private p2: number) {} }
