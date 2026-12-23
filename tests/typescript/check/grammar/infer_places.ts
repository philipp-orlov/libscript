type A = infer T;
type B<X> = X extends infer T ? infer U : never;
type C<X> = X extends [infer T, infer T] ? T : T;
type D<X> = X extends { a: infer T extends string; b: infer T extends number } ? T : never;
type E<X> = X extends { a: infer T extends string; b: infer T extends string } ? T : never;
type F<X> = X extends (infer U extends number ? 1 : 2) ? 3 : 4;
