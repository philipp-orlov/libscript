// @module: preserve
// @target: esnext
// @lib: esnext
// @filename: lib.ts
let x: number = '';
export default class A { x = 1 }
// @filename: e.ts
import source a from './lib';
import source b from './nope';
type T = a;
let t: typeof a = a;
t = 1;
a = 1;
a();
new a();
a[1];
a[Symbol.toStringTag].foo;
export { a };
import source c from './lib';
class X extends c {}
// @filename: f.ts
import { a } from './e';
a.foo;
let s: string = a
// @filename: g.ts
const x = import.source('./lib2');
(await x).foo;
import.source(1);
import.source();
import.source<string>('a');
export {}
// @filename: lib2.ts
let x: number = '';
export default 1
