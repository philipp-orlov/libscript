// @filename: tsconfig.json
{ "compilerOptions": { "typeRoots": ["./types"], "types": ["mine"] }, "files": ["main.ts"] }
// @filename: types/mine/index.d.ts
declare const MINE: 1;
// @filename: types/other/index.d.ts
declare const OTHER: 1;
// @filename: main.ts
MINE.foo; OTHER.foo;
