// @resolveJsonModule: true
// @filename: bad.json
{ a: 1, 'b': 2, "c": undefined, "d": [1,], "e": 01 }
// @filename: main.ts
import bad from "./bad.json";
bad.a.foo;
