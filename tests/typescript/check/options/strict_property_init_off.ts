// @strictPropertyInitialization: false
class A { x: string; y!: number; z; readonly w: { a: 1 }; #p: string; static s: string; m() { this.x.foo; this.w.a.foo; this.#p.foo; } }
new A().x.length;
let v: string; v.length;
