// @resolveJsonModule: true
// @filename: data.json
{ "name": "x", "nested": { "list": [1, "a", null, true], "empty": [], "obj": {} }, "a-b": 1.5, "arr": [{ "k": 1 }, { "k": 2, "z": "s" }] }
// @filename: list.json
[1, 2, 3]
// @filename: str.json
"text"
// @filename: main.ts
import data from "./data.json";
import * as ns from "./data.json";
import { name, nested } from "./data.json";
import list from "./list.json";
import str from "./str.json";
import none from "./none.json";
import data2 from "./data";
data.name.foo;
data.nested.list[0].foo;
data.nested.empty.foo;
data.nested.obj.foo;
data["a-b"].foo;
data.arr[0].z.foo;
data.nope;
ns.name.foo;
ns.default.name.foo;
name.foo;
nested.list.foo;
list[0].foo;
list.foo;
str.foo;
