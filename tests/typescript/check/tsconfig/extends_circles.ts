// @filename: tsconfig.json
{ "extends": ["./b.json", "./a.json", "./missing.json"], "files": ["main.ts"] }
// @filename: a.json
{ "extends": "./b.json", "compilerOptions": { "strict": true } }
// @filename: b.json
{ "extends": "./a.json", "compilerOptions": { "noSuchOption": 1 } }
// @filename: main.ts
export const x: number = null;
