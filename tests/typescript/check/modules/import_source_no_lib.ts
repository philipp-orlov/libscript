// @module: preserve
// @target: es2020
// @lib: es2020
// @filename: lib.ts
export default 1
// @filename: e.ts
import source a from './lib';
a.foo;
export const z = import.source('./lib');
z.foo
