function f(a: number, b: string, c?: boolean) {}
f();
f(1);
f(1, "a", true, 2);
f(1, "a", true, 2, 3);
function g(...a: number[]) {}
g(1, "a", 2);
g(...[1, 2]);
f(...[1, "a"]);
f(...([1, "a"] as const));
f(...([1, "a", true, 1] as const));
declare const arr: number[];
Math.max(...arr);
f(...arr);
function h(a: number, ...r: [string, boolean?]) {}
h(1);
h(1, "a");
h(1, "a", true, 1);
const z = () => 1;
z(1);
new (class { constructor(a: number) {} })();
(function (this: { x: 1 }) {})();
function k({ a }: { a: number }, [b]: [string]) {}
k();
