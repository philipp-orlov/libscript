declare function f<T extends string>(all: T[], def: NoInfer<T>): T;
f(["a", "b"], "a");
f(["a", "b"], "c");
declare function g<T>(x: T, y: NoInfer<T>): T;
g({ a: 1 }, { a: 1, b: 2 });
g(1, "s");
type X = NoInfer<string>;
const x: X = 1;
declare function h<S extends string>(o: { initial: NoInfer<S>; states: Record<S, { on?: NoInfer<S> }> }): S;
h({ initial: "idle", states: { idle: { on: "busy" }, busy: {} } });
h({ initial: "foo", states: { idle: { on: "bar" }, busy: {} } });
function k<T extends { a: number }>(x: NoInfer<T>) { x.a.length; const y: T = x; }
