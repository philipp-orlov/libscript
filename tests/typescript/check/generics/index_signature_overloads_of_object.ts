declare function entries<T>(o: { [s: string]: T } | ArrayLike<T>): [string, T][];
declare function entries(o: {}): [string, any][];
function f<T extends object, U, V extends {}>(a: T, b: U, c: V, d: object, e: {}) {
    let r: null = entries(a);
    r = entries(b);
    r = entries(c);
    r = entries(d);
    r = entries(e);
}
