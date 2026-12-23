type Funcs<T> = { [K in keyof T]: T[K] extends (...a: any[]) => any ? K : never }[keyof T];
interface S { a: string; f(): 1; g: (x: number) => string; h?: () => void }
const a: Funcs<S> = "a";
type OnlyF = Pick<S, "f" | "g">;
const b: OnlyF = { f: () => 2, g: x => x };
type Nn<T> = T extends null | undefined ? never : T;
const c: Nn<string | null> = null;
type If<C extends boolean, A, B> = C extends true ? A : B;
const d: If<true, 1, 2> = 2;
const e: If<boolean, 1, 2> = 3;
type IsNever<T> = [T] extends [never] ? true : false;
const f: IsNever<never> = false;
type IsAny<T> = 0 extends 1 & T ? true : false;
const g: IsAny<any> = false;
type Eq<A, B> = (<T>() => T extends A ? 1 : 2) extends (<T>() => T extends B ? 1 : 2) ? true : false;
const h: Eq<{ a: 1 }, { readonly a: 1 }> = true;
const i: Eq<string, string> = false;
const j: Extract<S[keyof S], string> = 1;
const k: Exclude<"a" | "b", "a"> = "a";
function l<T>(x: T): T extends string ? 1 : 2 { return typeof x === "string" ? 1 : 2; }
l("x").foo;
