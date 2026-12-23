interface List<T> { value: T; next?: List<T> }
const a: List<number> = { value: 1, next: { value: "a" } };
const b: List<number> = { value: 1, next: { value: 1, next: { value: true } } };
declare const c: List<string>;
const d: List<number> = c;
const e: List<string | number> = c;
c.next.next;
c.next?.next?.value.foo;
interface Nest<T> { v: T; n: Nest<Nest<T>> } declare const f: Nest<string>; const g: Nest<number> = f;
type Tree = { l?: Tree; r?: Tree; v: number }; const h: Tree = { v: 1, l: { v: 2, r: { v: 3, l: { v: "x" } } } };
interface X { y: Y }
interface Y { x: X; z: 1 }
interface X2 { y: Y2 }
interface Y2 { x: X2; z: 2 }
declare const x: X;
const x2: X2 = x;
class Node1 { parent: Node1 | null = null; kids: Node1[] = []; root() { let n: Node1 = this; while (n.parent) n = n.parent; return n; } }
new Node1().root().foo;
