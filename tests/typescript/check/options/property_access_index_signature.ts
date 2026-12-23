// @noPropertyAccessFromIndexSignature: true
declare const o: { [k: string]: number; known: number };
o.known;
o.any;
o["any"];
o.any = 1;
o?.any;
const { any } = o;
process.env;
declare const process: { env: Record<string, string | undefined> };
process.env.HOME;
process.env["HOME"].length;
class K { [k: string]: unknown; a = 1; m() { this.a; this.b; } }
declare const t: { [k: `a${string}`]: 1 };
t.abc;
t.b;
declare const d: { [n: number]: 1 };
d[0];
d.x;
delete o.any;
