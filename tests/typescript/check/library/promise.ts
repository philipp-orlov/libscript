declare function get(u: string): Promise<{ n: number }>;
get("a").then(x => x.n).then(n => n.foo).catch(e => e.foo).finally(x => x);
Promise.all([get("a"), 1, "s"]).then(([a, b, c]) => { a.n.foo; b.foo; c.foo; });
Promise.all([get("a"), get("b")]).then(xs => xs[2]);
Promise.race([get("a"), Promise.resolve("s")]).then(x => x.n);
Promise.allSettled([get("a")]).then(([r]) => { if (r.status === "fulfilled") r.value.n.foo; else r.reason.foo; r.value; });
Promise.any([get("a")]).then(x => x.foo);
new Promise(r => r(1)).then(x => x.foo);
new Promise<number>((res, rej) => { res("s"); res(); rej("x"); });
new Promise<void>(res => res());
new Promise<number>(res => res());
new Promise();
async function f() { const x = await get("a"); x.foo; const [a, b] = await Promise.all([get("a"), 2]); a.foo; b.foo; get("b").n; const y: { n: number } = get("a"); (await get("a")).n.foo; await Promise.reject(1); return x; }
f().n;
f().then(x => x.foo);
const p: Promise<string> = f();
Promise.withResolvers<number>().resolve("s");
Promise.resolve(get("a")).then(x => x.foo);
Promise.try(() => 1).then(x => x.foo);
