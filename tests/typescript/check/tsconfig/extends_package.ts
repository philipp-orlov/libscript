// @filename: tsconfig.json
{ "extends": "@scope/cfg", "compilerOptions": { "target": "es2022" } }
// @filename: node_modules/@scope/cfg/package.json
{ "name": "@scope/cfg", "tsconfig": "./base.json" }
// @filename: node_modules/@scope/cfg/base.json
{ "compilerOptions": { "noUncheckedIndexedAccess": true, "lib": ["es2020"] } }
// @filename: a.ts
const a = [1]; a[0].toFixed(); a.at(0); document; "a".replaceAll("a", "b");
