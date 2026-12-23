// @noUnusedLocals: true
// @filename: a.ts
export const v = 1;
export default class {};
export const w = 1;
// @filename: d.ts
import type from "./a";
new type();
import type, { v as v2 } from "./a";
import { v } from "./a";
import { v, w } from "./a";
import * as v from "./a";
import x from "./a";
import x from "./a";
// @filename: e.ts
declare module "q" { import z, { v } from "./a";
import { v as z, w } from "./a";
}
namespace N { import q = O;
import q = O;
import r = O;
}
namespace O { export const o = 1;
}
declare module "s" { import { v } from "./a";
export { v };
}
