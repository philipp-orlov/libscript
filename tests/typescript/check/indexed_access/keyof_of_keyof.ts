type A<E> = { on<K extends keyof keyof E>(k: K): void };
declare const a: A<{ a: 1;
b: 2 }>;
a.on("zz");
const z: keyof (string | number | symbol) = 1;
const y: keyof ("a" | "b") = 1;
const x: keyof (string | number) = true;
const w: keyof keyof { a: 1 } = true;
const u: keyof (string|symbol) = 1;
type T<E, K extends keyof keyof E> = K;
const t: T<any, any> = 1;
function f<E>(k: keyof keyof E) { k = 1;
const q: 1 = k;
}
