// @filename: a.ts
var shared = 1;
let scoped = 2;
interface G { a: number }
function gf() {}
class GC {}
type GT = 1;
const enum GE { A }
// @filename: b.ts
var shared: string;
let scoped = 3;
interface G { b: string }
function gf() {}
class GC {}
type GT = 2;
const g: G = { a: 1 };
shared.foo;
GE.A;
name = 1;
var name: string;
const location = 1;
let top = 1;
undefined = 1;
var undefined = 1;
let globalThis = 1;
// @filename: c.ts
export {};
let scoped = 4;
const g: G = { b: "" };
shared.foo;
function gf2() {}
class GC {}
const undefined = 1;
