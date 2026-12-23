const colors = { red: 1, green: 2 };
function f(k: string) { return colors[k]; }
function g(k: keyof typeof colors) { return colors[k].foo; }
function h(k: string) { if (k in colors) return colors[k as keyof typeof colors]; return colors[k as "blue"]; }
const m: Record<string, number> = colors;
m.blue.foo;
const n: Record<"red" | "blue", number> = colors;
const o: Partial<Record<"red" | "blue", number>> = colors;
o.blue.foo;
const p: { [k in "a" | "b"]?: number } = { a: 1, c: 2 };
const q = colors["red"].foo;
const r = colors["blue"];
const s = colors["rde"];
const t = colors.gren;
