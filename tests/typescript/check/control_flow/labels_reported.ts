// @allowUnusedLabels: false
a: for (;;) { break; }
b: for (;;) { break b; }
c: { }
d: { break d; }
const f = () => { x: 1 };
const g = () => { x: 1, 2 };
