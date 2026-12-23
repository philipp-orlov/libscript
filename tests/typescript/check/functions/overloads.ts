function f(a: string): string;
function f(a: number): number;
function f(a: any): any { return a; }
f("a").length;
f(1).toFixed();
f(true);
f();
f("a", 1);
declare let u: string | number;
f(u);
function g(a: string): string;
function g(a: number, b: number): number;
function g(a: any, b?: any) { return a; }
g(1);
g("a", "b");
g("a", 2, 3);
declare function h(a: { x: number }): 1;
declare function h(a: { y: number }): 2;
declare function h(a: { z: number; w: string }): 3;
h({ x: "s" });
h({ z: 1 });
h({});
function i(a: string): void;
function i(a: number): void;
function j(a: string): number;
function j(a: string) { return "x"; }
function k(a: string): void;
export function k(a: any) {}
