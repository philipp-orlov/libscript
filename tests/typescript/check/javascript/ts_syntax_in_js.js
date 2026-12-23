// @allowJs: true
let a: number = 1;
interface I {}
type T = 1;
enum E {}
function f(x?: string): void {}
class A { private x; readonly y; z?; abstract m(): void; }
const b = a as any;
const c = a!;
import type { q } from "./q";
class B implements I {}
function g<T>() {} g<string>();
namespace N { const x = 1; }
let d = <any>a;
import fs = require("fs");
export = 1;
function h(this: any) {}
function over();
const s = 1 satisfies any;
