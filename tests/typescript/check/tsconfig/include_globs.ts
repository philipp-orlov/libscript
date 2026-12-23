// @filename: tsconfig.json
{ "include": ["src/**/*.ts", "lib/?.ts", "x*"], "exclude": ["**/skip", "src/*.gen.ts"] }
// @filename: src/a.ts
export const s: string = "a.ts wrong" as unknown as number;
// @filename: src/deep/b.ts
export const s: string = 1;
// @filename: src/skip/c.ts
export const s: string = 1;
// @filename: src/d.gen.ts
export const s: string = 1;
// @filename: lib/e.ts
export const s: string = 1;
// @filename: lib/ff.ts
export const s: string = 1;
// @filename: x1.ts
export const s: string = 1;
// @filename: src/deep/node_modules/m.ts
export const s: string = 1;
// @filename: src/.hidden/n.ts
export const s: string = 1;
// @filename: src/view.tsx
export const s: string = 1;
