// @declaration: true
// The type of an exported value can have no end: then no declaration can be written.
type Check<T> = ((input: unknown) => T | undefined) | { [K in keyof T]: Check<T[K]> };
declare function read<T>(input: { [K in keyof T]: Check<T[K]> }): T;
interface Growing<T> {
    value: (input: unknown) => T;
    next: Growing<T[]>;
}
declare const growing: Growing<string>;
export const fromGrowing = read(growing);
interface Indexed { [key: string]: Indexed }
declare const indexed: Indexed;
export const fromIndexed = read(indexed);
interface Finite { leaf: (input: unknown) => string | undefined }
declare const finite: { node: Finite };
export const fromFinite = read(finite);
