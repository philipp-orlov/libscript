// @filename: base/tsconfig.json
{ "compilerOptions": { "strict": false, "noUnusedLocals": true, "noImplicitReturns": true }, "include": ["nothing"] }
// @filename: base/more.json
{ "extends": "./tsconfig.json", "compilerOptions": { "strictNullChecks": true, "noUnusedLocals": false } }
// @filename: tsconfig.json
{ "extends": ["./base/tsconfig.json", "./base/more.json"], "compilerOptions": { "noImplicitAny": true }, "include": ["*.ts"] }
// @filename: main.ts
export {};
const unused = 1;
let a: string = null;
function f(x) { if (x) return 1; }
function g(this: Date) { }
g();
class K { a: string; }
const h = [1].find(x => x).toFixed();
