// @module: esnext
// @filename: a.ts
export const a = 1;
// @filename: b.tsx
export const b = 1;
// @filename: d.d.ts
export const d: 1;
// @filename: dir/index.ts
export const i = 1;
// @filename: main.ts
import { a } from "./a.ts";
import { a as a2 } from "./a.js";
import { b } from "./b.tsx";
import { b as b2 } from "./b.jsx";
import { b as b3 } from "./b.js";
import { d } from "./d.d.ts";
import { d as d2 } from "./d";
import { i } from "./dir";
import { i as i2 } from "./dir/";
import { i as i3 } from "./dir/index.js";
import x from "./a.mjs";
import y from "./a.json";
import z from ".";
import w from "./dir/a";
import type { a as at } from "./a.ts";
a2.foo; b2.foo; d2.foo; i.foo; a.foo;
