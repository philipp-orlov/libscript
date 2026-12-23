// Types that only one expression asks for: errors without a file, next to those of the files.
// @lib: es5
// @target: es2022
// @module: esnext
// @moduleResolution: bundler
// @types: 
// @filename: a.ts
export function* numbers() {
    yield 1;
}
const text: number = "";
// @filename: b.ts
export function dispose(d: any) {
    using x = d;
}
export const later = import("./a");
const count: string = 1;
