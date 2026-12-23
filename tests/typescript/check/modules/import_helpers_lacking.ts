// @target: es2015
// @module: commonjs
// @lib: esnext
// @strict: true
// @importHelpers: true
// @moduleResolution: bundler
// @rewriteRelativeImportExtensions: true
// @filename: node_modules/tslib/index.d.ts
export declare function __classPrivateFieldGet(a: any, b: any, c: any): any;
export declare function __classPrivateFieldSet(a: any, b: any, c: any, d: any): any;
export type __rest = 1;
// @filename: m.ts
export default 1;
export const a = 1;
// @filename: main.ts
export async function f() {}
export async function* g(): AsyncGenerator<number, void> {
    yield* g();
}
export async function h(x: AsyncIterable<number>) {
    for await (const y of x) y;
}
export const { a, ...rest } = { a: 1, b: 2 };
let others: { b: number };
({ a: {}, ...others } = { a: 1, b: 2 });
export class P {
    #x = 1;
    static #s = 2;
    read() {
        return this.#x;
    }
    write() {
        this.#x = 2;
    }
    has(o: object) {
        return #x in o;
    }
}
export const K = class {
    static {}
};
export const o = {
    ["a" + K.name]: class {
        static #p = 1;
        m() {
            return o;
        }
    } as unknown,
};
export function u(d: Disposable) {
    using r = d;
}
// @filename: imports.ts
import x, { a } from "./m.ts";
import * as n from "./m.ts";
export * from "./m.ts";
export * as q from "./m.ts";
export const p = [x, a, n, import("./m.ts"), import("./m" + x)];
// @filename: specifier.ts
import { default as y } from "./m.ts";
export { default } from "./m.ts";
export { y };
// @filename: decorators.ts
function d(...args: any[]): any {}
@d
export class C {
    @d x = 1;
    @d ["a"] = 2;
    @d #m() {}
}
export const E = @d class {};
// @filename: script.ts
async function notAModule() {}
