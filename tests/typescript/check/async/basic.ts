async function a() { return 1; }
const x: number = a();
const y: Promise<string> = a();
async function b(): number { return 1; }
async function c(): Promise<number> { return "s"; }
async function d(): Promise<void> { return 1; }
async function e() { const v = await a(); v.foo; if (a()) {} if (await a()) {} a().toFixed(); a() + 1; (await a()) + "s"; }
const f = async (p: Promise<{ q: number }>) => (await p).q.foo;
async function g(p: Promise<number> | string) { const v = await p; v.foo; }
async function h(p: { then(f: (x: number) => void): void }) { (await p).foo; }
async function i(p: { then: 1 }) { (await p).then; }
class T { then(cb: () => void) {} } async function j() { await new T(); return new T(); }
async function k<T>(x: T) { const v = await x; const t: T = v; return v; }
const l: () => Promise<number> = async () => "s"; const m: () => number = async () => 1;
async function n(): PromiseLike<number> { return 1; } async function o(): Promise { }
let q = async function* () { yield 1; };
for (const z of q()) {}
async function r() { for await (const z of q()) z.foo; for await (const z of 1) {} for await (const z of [Promise.resolve("a")]) z.foo; }
