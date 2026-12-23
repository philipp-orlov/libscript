// @filename: tsconfig.json
{ "extends": ["./a.json", "./missing.json", "nopkg/tsconfig.json"], "compilerOptions": {} }
// @filename: a.json
{ "extends": "./b.json" }
// @filename: b.json
{ "extends": "./a.json" }
// @filename: a.ts
const x: number = "s";
