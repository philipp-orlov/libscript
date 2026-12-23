// @allowJs: true
// @checkJs: true
// @maxNodeModuleJsDepth: 1
// @filename: node_modules/p/package.json
{ "name": "p", "main": "index.js" }
// @filename: node_modules/p/index.js
exports.a = 1; exports.f = function (x) { return x.foo; }; "a" * 1;
// @filename: main.ts
import { a, f, z } from "p"; a.foo; f(1);
