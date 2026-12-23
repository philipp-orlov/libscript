function v<T extends object, U extends { a: 1 }, V>(obj: T, o: object, u: U, both: V & object, rec: object & { [s: string]: 1 }) {
    const a: { [s: string]: unknown } | { a: 1 } = obj;
    const b: { [s: string]: number } | { a: 1 } = obj;
    const c: { [s: string]: unknown } | { a: 1 } = o;
    const d: { [s: string]: unknown } | { b: 1 } = u;
    const e: { [s: string]: number } = both;
    const f: { [s: string]: number } = rec;
    const g: { [s: string]: unknown } = obj;
}
