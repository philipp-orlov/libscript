class Box<T> { constructor(public v: T) {} }
class Pair<A, B> { constructor(public a: A, public b: B) {} }
const a: Box<Box<string>> = new Box(new Box(1));
const b: Pair<Box<number>, string[]> = new Pair(new Box("x"), ["a"]);
const src = new Pair(new Box("x"), ["a"]);
const c: Pair<Box<number>, string[]> = src;
const d: Map<string, Box<number>[]> = new Map([["a", [new Box("s")]]]);
declare const m: Map<string, Box<string>[]>;
const e: Map<string, Box<number>[]> = m;
const f: Promise<Box<number>> = Promise.resolve(new Box("s"));
function g(): Box<{ x: { y: number } }> { return new Box({ x: { y: "s" } }); }
const h: Box<() => number> = new Box(() => "s");
