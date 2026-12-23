type F<T> = { [K in T & string]: T[K] extends string ? 1 : F<T[K]> };
type G<T> = { [K in T & string]: T[K] };
type H<T> = { [K in T & string]: T[K] extends string ? { k: `${K}`;
t: T[K] } : 2 }[keyof T & string];
type I<T> = { [K in  T & string]: T[K] extends string ? { t: T[K] } : I<T[K]> }[keyof T & string];
