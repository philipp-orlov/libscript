interface T { a?: string; m?(): number; readonly r: number }
let t: T = { r: 1 };
t = { a: undefined, r: 1 }; t = { a: null, r: 1 }; t = { m: () => "s", r: 1 }; t = { m: undefined, r: 1 };
const s1 = { a: 1, r: 1 }; t = s1;
interface U { a: string } let u: U = t; u = { a: t.a };
t.m(); t.m?.().toFixed(); t.m!().x;
interface Get { (): string; prop: number }
let g: Get = () => "s";
g = Object.assign(() => "s", { prop: 1 }); g = Object.assign(() => 1, { prop: 1 });
interface V { m(x: number): void; f: (x: number) => void }
let v: V = { m(x: 1) {}, f(x: 1) {} };
let w: { k: string | undefined } = {}; let w2: { k?: string } = { k: 1 };
let z: { [k: string]: number } = { a: 1, b: undefined };
let ar: ArrayLike<number> = { length: 1, 0: "a" };
