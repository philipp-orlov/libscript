// @module: es2022
// @target: es2022
// @lib: esnext
// @moduleResolution: bundler
// @filename: lib.ts
export default 1
// @filename: e.ts
import source a from './lib';
a.foo;
const v = import.source('./nope')
