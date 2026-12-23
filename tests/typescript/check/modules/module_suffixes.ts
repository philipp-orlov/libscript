// @filename: tsconfig.json
{ "compilerOptions": { "moduleSuffixes": [".ios", ""], "module": "preserve" }, "files": ["main.ts"] }
// @filename: a.ios.ts
export const v = "ios";
// @filename: a.ts
export const v = 1;
// @filename: b.ts
export const w = 1;
// @filename: main.ts
import { v } from "./a"; import { w } from "./b"; v.foo; w.foo; import { z } from "./c";
