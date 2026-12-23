// @resolveJsonModule: true
// @module: esnext
// @filename: data.json
{ "name": "x", "n": 1, "list": [1, "a", null], "nested": { "deep": true }, "default": 3 }
// @filename: arr.json
[{ "a": 1 }, { "b": "s" }]
// @filename: main.ts
import data from "./data.json";
import * as ns from "./data.json";
import { name, missing } from "./data.json";
import arr from "./arr.json";
import nope from "./nope.json";
data.name.foo; data.n.foo; data.list[0].foo; data.nested.deep.foo; data.other;
ns.name; name.foo; arr[0].a.foo; arr[1].c;
const typed: { name: number } = data;
