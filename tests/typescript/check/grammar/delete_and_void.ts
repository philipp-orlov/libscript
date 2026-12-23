const o: { a?: number; b: number; readonly c?: number } = { b: 1 };
delete o.a;
delete o.b;
delete o.c;
delete o;
delete o?.a;
delete 1;
delete f();
function f() { return o; }
class A { #x?: number; y?: number; g() { delete this.#x; delete this.y; delete this; } }
enum E { a }
delete E.a;
void 0, typeof 1, void f();
