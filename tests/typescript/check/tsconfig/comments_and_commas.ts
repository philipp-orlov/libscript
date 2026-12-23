// @filename: tsconfig.json
{
  // a comment
  "compilerOptions": { /* one */ "strict": true, "noUnusedLocals": true, },
  "include": ["src",],
}
// @filename: src/main.ts
export { }; const a = 1; const s: string = 2;
// @filename: other.ts
const wrong: string = 1;
