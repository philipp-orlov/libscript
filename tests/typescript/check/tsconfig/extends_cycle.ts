// @filename: a.json
{ "extends": "./tsconfig.json", "compilerOptions": { "strict": false } }
// @filename: tsconfig.json
{ "extends": "./a.json" }
// @filename: main.ts
let a: string = null;
