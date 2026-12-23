declare const s: string;
declare function text<T>(x: T & string): T;
declare function count<T>(x: T & number): T;
declare function object<T>(x: T & { a: string }): T;
declare function mixed<T>(x: T & (string | number)): T;
text("a").foo;
text(s).foo;
text("a" as "a" | "b").foo;
text(null! as "a" & { x: 1 }).foo;
count(1).foo;
enum E { A, B }
count(E.A).foo;
object({ a: "", b: 1 }).foo;
mixed("a").foo;
declare const either: (<T>(x: T) => T) | ((x: string) => number);
either("a").foo;
either(1);
declare const withCallback: (<T>(x: T, y: (z: T) => void) => T) | ((x: string, y: (z: string) => void) => number);
withCallback("m", z => z.foo).foo;
