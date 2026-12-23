// @allowJs: true
// @checkJs: true
// @declaration: true
// @module: commonjs
// @filename: index.cjs
Object.defineProperty(exports, "api", { value: require("pkg") });
// @filename: node_modules/@types/pkg/index.d.ts
interface Hidden {}
declare const obj: { fn(x: Hidden): void };
export = obj;
