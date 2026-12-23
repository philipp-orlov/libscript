interface Events { a: string; b: { n: number } }
class Bus<E> { on<K extends keyof E>(k: K, f: (e: E[K]) => void) { } emit<K extends keyof E>(k: K, ...a: E[K] extends void ? [] : [E[K]]) { } }
const b = new Bus<Events>();
b.on("a", e => e.foo);
b.on("b", e => e.n.foo);
b.on("c", e => e);
b.emit("a", 1);
b.emit("a");
b.emit("b", { n: "x" });
const v = new Bus<{ z: void }>(); v.emit("z"); v.emit("z", 1);
function relay<E extends { a: string }>(x: Bus<E>) { x.emit("a", "x"); x.on("a", e => e.foo); }
