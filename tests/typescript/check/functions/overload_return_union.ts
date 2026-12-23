function f(x: string): string;
function f(x: number): number;
function f(x: string | number): string | number { return x; }
f("a").foo; f(1).foo; f(Math.random() > 1 ? "a" : 1);
function g(x: string): string;
function g(x: number): string { return ""; }
function h(x: string, y?: number): void;
function h(x: string): void { }
function i(): void;
function i(x: string): void { }
function j(x: "a"): 1;
function j(x: string): number;
function j(x: string) { return "x"; }
declare const k: typeof f;
k("a").foo;
const l: (x: string) => string = f;
const m: (x: number) => string = f;
const n: (x: boolean) => string = f;
