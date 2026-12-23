// @resolveJsonModule: false
// @filename: data.json
{ "a": 1 }
// @filename: main.ts
import data from "./data.json";
data.a.foo;
const x: string = data;
