// @filename: base/one.json
{ "compilerOptions": { "noUnusedLocals": true, "strict": false } }
// @filename: base/two.json
{ "compilerOptions": { "strict": true, "noUnusedLocals": null } }
// @filename: tsconfig.json
{ "extends": ["./base/one.json", "./base/two"], "compilerOptions": { "noUnusedParameters": true } }
// @filename: main.ts
export function f(x: number) { const a = 1; let s: string = null; }
