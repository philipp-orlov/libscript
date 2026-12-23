type Grow<T, K extends string> = T | { [P in K]: Grow<T, K> }[K];
type Loop = Grow<number, "again">;
declare const loop: Loop;
const nothing: null = loop;
