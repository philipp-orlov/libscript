function f<T extends unknown[], U extends any[]>(
  both: [...(T & U)], strings: [...(T & string[])], tagged: [1, ...(T & { x: 1 })], union: [...(T | U)],
  readonlyArray: [...(readonly string[] & { x: 1 })], tuple: [...([1, 2] & { x: 1 })]) {
  both.foo;
  strings.foo;
  tagged.foo;
  union.foo;
  readonlyArray.foo;
  tuple.foo;
  const t: T = both;
}
type S<T extends any[]> = [...(T & string[])];
let s1: S<["a", "b"]> = 1;
let s2: S<number[]> = 1;
let s3: S<any> = 1;
let s4: S<never> = 1;
