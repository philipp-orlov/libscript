// @filename: tsconfig.json
{
  "compilerOptions": { "target": "es5", "module": "amd", "outFile": "x.js", "baseUrl": ".", "downlevelIteration": true, "moduleResolution": "classic", "alwaysStrict": false, "esModuleInterop": false, "allowSyntheticDefaultImports": false, "charset": "x", "keyofStringsOnly": true, "noImplicitUseStrict": true, "importsNotUsedAsValues": "error", "suppressImplicitAnyIndexErrors": true }
}
// @filename: a.ts
const x: number = "s";
