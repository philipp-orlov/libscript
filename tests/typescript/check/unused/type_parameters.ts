// @noUnusedParameters: true
// @noUnusedLocals: true
export function f<T>(x: number) { return x; }
export function g<T, U>(x: U) { return x; }
export class C<T> { m<V>() {} }
export interface I<T> {}
export type A<T> = 1;
export type Cond<T> = T extends { a: infer U; b: infer V } ? U : never;
export type M = { [K in "a" | "b"]: 1 };
export function h<_T>() {}
export type R<T> = R<T>[];
export interface J { m<T>(): void }
