// @filename: dir/index.ts
export const d = 1;
// @filename: both.ts
export const which = "file";
// @filename: both/index.ts
export const which = 1;
// @filename: x.tsx
export const x = 1;
// @filename: y.d.ts
export const y: 1;
// @filename: z.mts
export const z = 1;
// @filename: w.cts
export const w = 1;
// @filename: main.ts
import { d } from "./dir";
import { d as d2 } from "./dir/index";
import { which } from "./both";
import { which as w2 } from "./both/";
import { x } from "./x";
import { x as x2 } from "./x.js";
import { x as x3 } from "./x.jsx";
import { y } from "./y";
import { z } from "./z";
import { z as z2 } from "./z.mjs";
import { w } from "./w.cjs";
import { q } from "./dir/none";
import { r } from "./Dir2";
import { t } from "./y.d.ts";
import { u } from "./x.tsx";
import {} from ".";
import {} from "..";
d.foo; which.foo; w2.foo; x3.foo; y.foo; z2.foo; w.foo;
