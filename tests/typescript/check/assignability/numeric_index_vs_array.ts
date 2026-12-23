interface Like { [n: number]: string; length: number }
let a: Like = ["a"];
a = [1];
a = "abc";
a = { length: 1, 0: "x" };
a = { length: 1, 0: 1 };
a = { 0: "x" };
a = new Uint8Array(1);
let b: ArrayLike<string> = a;
let c: string[] = a;
let d: Iterable<string> = a;
d = "abc";
d = new Set([1]);
d = new Map<string, string>();
