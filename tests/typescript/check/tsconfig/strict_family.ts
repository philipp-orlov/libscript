// @filename: tsconfig.json
{ "compilerOptions": { "strict": true, "strictNullChecks": false, "noImplicitAny": false } }
// @filename: main.ts
let a: string = null;
function f(x) { return x.foo; }
class K { x: string; }
declare let g: (x: { a: 1 }) => void;
declare let h: (x: { a: 1; b: 2 }) => void;
g = h;
f.call(1);
try { } catch (e) { e.foo; }
