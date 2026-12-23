// @noUnusedParameters: true
export function none(a: number, a: string) { }
export function first(a: number, a: string) { return a.foo; }
export function many(a: number, a: string, { a }: any, ...a: any[]) { }
export function withVar(a: number) { var a: number; }
export function withFunction(a: 1, a: 1) { function a() { } }
export function underscore(_a: 1, _a: 2) { }
export class C { constructor(private a: 1, a: 2) { } m(b: any, b: any) { } }
export const arrow = (b: 1, b: 2) => 1;
