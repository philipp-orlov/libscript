type A<T> = { [K in keyof T & string as [K] extends ['a'] ? 'x' : 'y']: 1 };
function a<T>(k: keyof A<T>): 'x' | 'y' { return k; }
type B<T> = { [K in keyof T & string as K extends 'a' ? 'x' : 'y']: 1 };
function b<T>(k: keyof B<T>): 'x' | 'y' { return k; }
function c<T>(k: keyof A<T>) { const n: null = k; }
