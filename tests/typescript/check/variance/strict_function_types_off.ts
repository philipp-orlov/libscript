// @strictFunctionTypes: false
interface Animal { name: string } interface Dog extends Animal { bark(): void }
declare let fa: (x: Animal) => void, fd: (x: Dog) => void;
fa = fd; fd = fa;
interface Contra<T> { set: (x: T) => void }
declare let ca: Contra<Animal>, cd: Contra<Dog>, cs: Contra<string>;
ca = cd; cd = ca; ca = cs;
let f: (x: string) => void = (x: number) => {};
let g: (x: string | number) => void = (x: number) => {};
declare let cb: (f: (x: Dog) => void) => void; cb = (f: (x: Animal) => void) => {};
