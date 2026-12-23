class A { static make() { return new A(); } a = 1; } class B { static make() { return new B(); } b = 1; }
let x: typeof A = B;
let y: { make(): { a: number } } = A;
y = B;
let z: new () => A = A;
z = B;
let w: { new(): A; make(): A } = A;
class C extends A { c = 1; } x = C;
let v: typeof C = A;
const u: { prototype: A } = C;
const t: { prototype: B } = C;
const s: Function = A;
const r: () => A = A;
