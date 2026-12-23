function a(...x: number[], y: number) { }
function b(...x?: number[]) { }
function c(...x: number[] = []) { }
function d(...x: number) { }
function e<T>(...x: T) { }
function f<T extends unknown[]>(...x: T) { }
const [...g, h] = [1, 2];
const { ...i, j } = { j: 1 };
const [...k = []] = [1];
const [...[l, m]] = [1, 2];
let o: number[], p; [...o, p] = [1, 2];
