async function a() { return 1; }
async function b(): Promise<string> { return 1; }
async function c(): number { return 1; }
async function d() { const x = a(); x.toFixed(); (await x).foo; }
const e = async () => { throw new Error(); };
e().foo;
a().then(x => x.foo).catch(e => e.foo).finally(() => 1).foo;
a().then(x => "s").then(x => x.foo);
a().then(1);
Promise.all([a(), "x", b()]).then(([p, q, r]) => { p.foo; q.foo; r.foo; });
Promise.race([a(), b()]).then(x => x.foo);
Promise.allSettled([a()]).then(([x]) => { if (x.status === "fulfilled") x.value.foo; else x.reason.foo; });
new Promise<number>((res, rej) => { res("x"); res(); rej(1); });
new Promise(res => res()).then(x => x.foo);
if (a()) { }
a() + 1;
for (const x of a()) { }
async function f(x: Promise<Promise<number>>) { (await x).foo; }
await 1;
