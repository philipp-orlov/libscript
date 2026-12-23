// @filename: tsconfig.json
{ "extends": ["./base/one.json", "./base/two"], "compilerOptions": { "noUnusedLocals": false } }
// @filename: base/one.json
{ "compilerOptions": { "strict": false, "noUnusedLocals": true, "noUnusedParameters": true }, "include": ["nothing"] }
// @filename: base/two.json
{ "compilerOptions": { "noImplicitAny": true, "noImplicitReturns": true }, "include": ["../src"] }
// @filename: src/a.ts
function f(x, y: number) { if (x) return 1; }
let n: number = null; const unused = 1; export {};
