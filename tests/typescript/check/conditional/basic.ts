type IsStr<T> = T extends string ? "yes" : "no";
const a: IsStr<"x"> = "no";
const b: IsStr<string | number> = "maybe";
const c: IsStr<never> = "yes";
const d: IsStr<any> = "maybe";
type NoDist<T> = [T] extends [string] ? 1 : 2;
const e: NoDist<string | number> = 1;
const f: NoDist<never> = 2;
type Name<T> = T extends string ? "string" : T extends number ? "number" : T extends (...a: any[]) => any ? "function" : "object";
const g: Name<() => void> = "object";
function h<T>(x: T): IsStr<T> { if (typeof x === "string") return "yes"; return "no"; }
declare function k<T>(x: T): IsStr<T>;
const l: "yes" = k("s");
const m: "yes" = k(1);
type Ex = Exclude<"a" | "b" | "c", "a">;
const n: Ex = "a";
const o: Extract<string | number, number> = "s";
const p: NonNullable<string | null> = null;
function q<T>(x: IsStr<T>) { const s: string = x; const n: number = x; }
