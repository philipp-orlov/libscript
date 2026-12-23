interface A { [a: string, b: string]: string; }
interface B { [a?: string]: string; }
interface C { [...a: string[]]: string; }
interface D { [a: string = "a"]: string; }
interface E { [public a: string]: string; }
interface F { [a: string]; }
interface G { [a]: string; }
interface H { [a: "x" | "y"]: string; }
interface I { [a: boolean]: string; }
interface J<T extends string> { [a: T]: string; }
interface K { [a: string]: number; [b: string]: number; }
interface L { [a: string | number]: number; [b: symbol]: 1; [c: `x${string}`]: 2; }
