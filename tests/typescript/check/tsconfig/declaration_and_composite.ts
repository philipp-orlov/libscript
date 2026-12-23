// @filename: tsconfig.json
{ "compilerOptions": { "composite": true, "declaration": false, "incremental": false, "tsBuildInfoFile": "x", "declarationMap": true, "emitDeclarationOnly": true, "isolatedDeclarations": true }, "files": ["main.ts"] }
// @filename: main.ts
import { b } from "./b"; export const a = b;
// @filename: b.ts
export const b = 1;
