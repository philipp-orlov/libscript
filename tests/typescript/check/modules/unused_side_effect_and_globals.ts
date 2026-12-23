// @filename: globals.d.ts
declare const VERSION: string;
interface Window2 { a: 1 }
declare function gtag(x: string): void;
declare namespace App { interface User { id: number } }
// @filename: script.ts
const shared = 1; function helper() { return shared; } type Shared = "a";
// @filename: mod.ts
export { };
const shared = "x";
shared.foo;
VERSION.foo;
helper().foo;
gtag(1);
const u: App.User = { id: "x" };
const s: Shared = "b";
globalThis.VERSION;
globalThis.shared;
globalThis.helper();
var inMod = 1;
globalThis.inMod;
window.gtag("a");
self.nope;
// @filename: script2.ts
const shared = 2; function helper() { } let VERSION = 1; inMod;
