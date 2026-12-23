// @filename: tsconfig.json
{ "compilerOptions": { "types": ["*"] } }
// @filename: node_modules/@types/one/index.d.ts
declare const ONE: 1;
// @filename: node_modules/@types/two/index.d.ts
declare const TWO: 2;
// @filename: main.ts
ONE.foo; TWO.foo; THREE;
