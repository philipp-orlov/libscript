interface U { id: number; name: string; email?: string }
const a: Pick<U, "id" | "nme"> = { id: 1 };
const b: Omit<U, "id"> = { id: 1, name: "a" };
const c: Record<"x" | "y", number> = { x: 1 };
const d: Required<U> = { id: 1, name: "a" };
const e: Readonly<U> = { id: 1, name: "a" };
e.id = 2;
const f: Partial<U> = { id: "1" };
const g: Record<string, U> = { a: { id: 1 } };
const h: Record<U, string> = {};
type K = keyof Omit<U, "id">;
const i: K = "id";
const j: Awaited<Promise<Promise<string>>> = 1;
const k: Uppercase<"abc"> = "abc";
const l: Uncapitalize<"ABC"> = "ABC";
const m: Lowercase<string> = "ABC";
function up<T extends Partial<U>>(p: T, q: Pick<U, keyof U>) { q = p; p = q; }
const n: Pick<Record<string, number>, "a"> = { a: "s" };
