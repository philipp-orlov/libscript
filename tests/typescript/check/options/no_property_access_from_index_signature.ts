// @noPropertyAccessFromIndexSignature: true
declare const o: { [k: string]: number; known: number };
o.known;
o.other;
o["other"];
o?.other;
o.other = 1;
delete o.other;
const { other } = o;
declare const p: { [k: `data-${string}`]: 1; x?: 2 };
p.x;
p["data-a"];
process.env.X;
declare const process: { env: Record<string, string | undefined> };
