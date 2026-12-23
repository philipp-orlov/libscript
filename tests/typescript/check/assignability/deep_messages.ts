interface A { p: { q: { r: { s: string[] }[] } } } interface B { p: { q: { r: { s: number[] }[] } } }
declare let a: A; declare let b: B; a = b;
declare let c: () => () => { x: string }; declare let d: () => () => { x: number }; c = d;
declare let e: Map<string, { v: 1 }>; declare let f: Map<string, { v: 2 }>; e = f;
declare let g: Promise<Promise<string>[]>; declare let h: Promise<Promise<number>[]>; g = h;
declare let i: { m(x: { a: string }): void }; declare let j: { m(x: { a: number }): void }; i = j;
declare let k: { f: (x: { a: string }) => void }; declare let l: { f: (x: { a: number }) => void }; k = l;
declare let m: [string, { a: [1] }]; declare let n: [string, { a: [2] }]; m = n;
declare let o: { a: { b: string } | null }; declare let p: { a: { b: number } | undefined }; o = p;
declare let q: { "a-b": { 1: string } }; declare let r: { "a-b": { 1: number } }; q = r;
class K<T> { v!: T; } declare let s: K<K<string>>; declare let t: K<K<number>>; s = t;
