export const empty: C<string> = {};
interface A<T> { inherited: () => T; }
interface B<T> extends A<T> { own: (x: T) => Required<T>; }
interface C<T> extends B<T> {}
declare const narrow: C<{ a: string }>;
export const wide: C<{ a: string; b?: number }> = narrow;
