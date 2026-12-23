interface A extends { }
interface B { x: number = 1 }
interface C { x() { } }
interface D implements A { }
interface E { public x: number; }
interface F { [x]: number; [y: string, z: string]: number; [w?: string]: number; }
interface { }
interface G extends A extends A { }
