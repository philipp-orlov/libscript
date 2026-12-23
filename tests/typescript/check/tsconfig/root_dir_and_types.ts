// @filename: tsconfig.json
{ "compilerOptions": { "rootDir": "src", "types": ["foo"], "typeRoots": ["./typings"], "outDir": "dist", "resolveJsonModule": true } }
// @filename: typings/foo/index.d.ts
declare const foo: number;
// @filename: src/a.ts
import j from "../data.json"; foo.x; j.v.foo;
// @filename: data.json
{ "v": 1 }
// @filename: b.ts
const q: string = 1;
