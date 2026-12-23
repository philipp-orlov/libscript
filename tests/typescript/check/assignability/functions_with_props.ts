interface F { (x: number): string; tag: string }
const a: F = x => `${x}`;
const b: F = Object.assign((x: number) => `${x}`, { tag: 1 });
const c: F = Object.assign((x: number) => `${x}`, { tag: "a" });
function d(x: number) { return "a"; } d.tag = "t"; const e: F = d;
function f(x: number) { return 1; } f.tag = "t"; const g: F = f;
const h: { (x: number): string } = a;
const i: { tag: string } = a;
const j: { tag: number } = a;
const k: { name: string; length: number } = a;
const l: { call: 1 } = a;
