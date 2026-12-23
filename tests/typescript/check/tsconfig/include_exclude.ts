// @filename: tsconfig.json
{ "include": ["src", "lib/*.ts"], "exclude": ["src/skip", "**/*.spec.ts"], "files": ["root.ts"] }
// @filename: src/a.ts
const a: number = "a";
// @filename: src/skip/b.ts
const b: number = "b";
// @filename: src/deep/c.ts
const c: number = "c"; import "../skip/b";
// @filename: src/x.spec.ts
const d: number = "d";
// @filename: lib/e.ts
const e: number = "e";
// @filename: lib/sub/f.ts
const f: number = "f";
// @filename: root.ts
const g: number = "g";
// @filename: other.ts
const h: number = "h";
// @filename: src/i.js
const i = 1; i();
// @filename: src/.hidden/j.ts
const j: number = "j";
