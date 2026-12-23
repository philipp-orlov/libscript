// @allowJs: true
// @checkJs: true
// @declaration: true
// @module: commonjs
// @filename: x.js
if (!!true) {
    module.exports = { a: 1 };
}
else {
    module.exports = { b: "hello" };
}
// @filename: y.js
const x = require("./x");
const a = x.a;
const b = x.b;
