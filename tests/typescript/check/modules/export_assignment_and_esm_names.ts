// @filename: a.ts
export let count = 0; export const fixed = 1; export function f() { } export class K { static v = 1; }
// @filename: b.ts
import { count, fixed, f, K } from "./a"; import * as ns from "./a"; import d from "./a";
count = 1;
count++;
fixed = 2;
f = null!;
ns.count = 1;
ns.f = f;
ns = 1;
delete ns.count;
K.v = 2;
K = K;
({ count } = { count: 1 });
[fixed] = [1];
for (count of [1]) { } ns["fixed"] = 2;
export { count as c1, count as c1 }; export const c1 = 1; export { f }; export { f }; export * from "./a";
