interface Cat { kind: "cat"; meow(): void; name: string }
interface Dog { kind: "dog"; bark(): void; name: number }
declare let p: Cat | Dog;
p.name.toString();
p.meow();
p.barks;
const n: string = p.name;
p.name = "x";
p.kind = "cat";
declare let f: ((x: string) => string) | ((x: number) => number);
f("a");
f(1);
declare let arr: string[] | number[];
arr.forEach(x => x.toString());
arr.push(1);
arr.map(x => x);
const first: string = arr[0];
declare let maybe: { a: { b: string } } | undefined;
maybe.a;
maybe?.a.c;
