// @module: commonjs
// @filename: node_modules/m/index.d.ts
declare const _default: { (): 1; prop: 2 }; export default _default; export const named: 3;
// @filename: node_modules/n/index.d.ts
declare function n(): 4; export = n;
// @filename: main.ts
import m, { named } from "m";
import * as ms from "m";
import mr = require("m");
import n from "n";
import * as ns from "n";
import nr = require("n");
import { default as nd } from "n";
m().foo;
m.prop.foo;
ms.default().foo;
ms();
mr.default().foo;
named.foo;
n().foo;
ns();
ns.default().foo;
nr().foo;
nd().foo;
