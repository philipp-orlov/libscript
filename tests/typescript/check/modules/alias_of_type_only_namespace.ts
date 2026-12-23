// @module: commonjs
// @filename: a.ts
export class A {}
// @filename: b.ts
import type * as a from "./a";
import A = a.A;
import aa = a;
export { a, A };
// @filename: c.ts
import * as b from "./b";
import A = b.a.A;
new A();
