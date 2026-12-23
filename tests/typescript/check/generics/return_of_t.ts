function a<T>(x: T): T { return {}; }
function b<T extends string>(): T { return "a"; }
function c<T extends object>(x: T): T { return { ...x }; }
function d<T extends { k: 1 }>(x: T): T { return { k: 1 }; }
function e<T>(x: T): T[] { return [x, 1]; }
function f<T extends unknown[]>(...x: T): T { return x; }
function g<T, U extends T>(t: T, u: U): U { return t; }
function h<T, U extends T>(t: T, u: U): T { return u; }
function i<T extends number>(x: T): T { return x + 1; }
function j<T>(x: T): T extends null ? 1 : 2 { return x === null ? 1 : 2; }
function k<T extends "a" | "b">(x: T): { [K in T]: 1 } { return { [x]: 1 }; }
function l<T>(x: T): NonNullable<T> { return x; }
function m<T>(x: T): NonNullable<T> { return x!; }
