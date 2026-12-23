// @target: es2022
// @module: esnext
// @lib: esnext
// @types: 
// @strict: true
// @importHelpers: true
// @moduleResolution: bundler
// @experimentalDecorators: true
// @emitDecoratorMetadata: true
// @filename: legacy.ts
function d(...args: any[]): any {}
@d
export class C {
    constructor(@d private x: number) {}
    @d m(@d y: string) {}
}
// @filename: private.ts
export class P {
    #x = 1;
    read() {
        return this.#x;
    }
}
// @filename: none.ts
export async function f() {}
export class Q extends Array<number> {
    m() {
        return [...this, ...[1]];
    }
}
declare class R {
    #x: number;
}
