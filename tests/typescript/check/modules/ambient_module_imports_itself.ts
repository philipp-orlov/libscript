// @module: preserve
// @moduleResolution: bundler
// @filename: declarations.d.ts
declare module "foo" {
    import _foo from "foo";
    export function isFoo(value: unknown): boolean;
}
// @filename: a.ts
fooGlobal;
// @filename: node_modules/foo/package.json
{ "name": "foo", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/foo/index.d.ts
declare global { var fooGlobal: string; }
export default function foo(value: unknown): boolean;
