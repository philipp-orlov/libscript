type Eq<A, B> = (<T>() => T extends A ? 1 : 2) extends (<T>() => T extends B ? 1 : 2) ? true : false;
type Expect<T extends true> = T;
type R = [
  Expect<Eq<string, string>>,
  Expect<Eq<string, number>>,
  Expect<Eq<any, unknown>>,
  Expect<Eq<{ a: 1 }, { readonly a: 1 }>>,
  Expect<Eq<{ a: 1 } & { b: 2 }, { a: 1; b: 2 }>>,
  Expect<Eq<{ a?: 1 }, { a?: 1 | undefined }>>,
  Expect<Eq<1 | 2, 2 | 1>>,
  Expect<Eq<never, never>>,
  Expect<Eq<[a: 1], [1]>>,
];
type IsAny<T> = 0 extends 1 & T ? true : false;
const a: IsAny<any> = false; const b: IsAny<unknown> = true; const c: IsAny<never> = true;
