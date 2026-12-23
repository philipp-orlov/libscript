interface Chain<T> { map<U>(f: (x: T) => U): Chain<U>; filter<S extends T>(f: (x: T) => x is S): Chain<S>; filter(f: (x: T) => boolean): this; tap(f: (x: T) => void): this; value(): T[] }
declare function chain<T>(xs: T[]): Chain<T>;
chain([1, "a", null]).filter((x): x is string | number => x !== null).map(x => x.foo);
chain([1]).map(x => `${x}`).tap(x => x.foo).filter(x => x.length > 1).value().foo;
chain([1]).filter(x => x).value();
chain([1]).map();
interface Node2 { child?: this; add(x: this): this }
interface Leaf extends Node2 { leaf: 1 }
declare const l: Leaf;
l.child?.leaf.foo;
l.add({} as Node2);
l.add(l).leaf.foo;
