// @module: esnext
// @filename: a.ts
export {};
{ import x from "./b"; import type { q } from "./b"; }
if (1) { export * from "none"; export * as k from "none2"; export { z } from "./b"; }
{ import e = require("none3"); import "side"; }
function f() { import a from "none4"; export { a2 } from "none5"; }
namespace N { { import b from "none6"; } }
class C { static { import a from "none7"; } }
// @filename: script.ts
{ import y from "./b"; export * from "none8"; }
switch (1) { case 1: import w from "none9"; }
// @filename: b.ts
export const z = 1;
