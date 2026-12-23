interface Config { server: { host: string; port: number; tls: { cert: string; keys: string[] } }; plugins: { name: string; run(x: number): string }[] }
const src = { server: { host: "h", port: "80", tls: { cert: "c", keys: ["a"] } }, plugins: [] };
const a: Config = src;
const src2 = { server: { host: "h", port: 80, tls: { cert: "c", keys: [1] } }, plugins: [] };
const b: Config = src2;
const src3 = { server: { host: "h", port: 80, tls: { cert: "c", keys: [] } }, plugins: [{ name: "p", run: (x: string) => x }] };
const c: Config = src3;
const src4 = { server: { host: "h", port: 80 }, plugins: [] };
const d: Config = src4;
const src5 = { server: { host: "h", port: 80, tls: { cert: "c", keys: [] } }, plugins: [{ name: "p", run: (x: number) => x }] };
const e: Config = src5;
declare function use(c: Config): void;
use(src);
use({ ...src2, plugins: null });
