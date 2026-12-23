// @noFallthroughCasesInSwitch: true
// @allowUnusedLabels: false
declare const x: number;
switch (x) { case 1: case 2: x; break; case 3: x; case 4: { x; } default: x; }
switch (x) { case 1: if (x) break; case 2: throw 1; case 3: x; }
function f() { switch (x) { case 1: return; case 2: for (;;) {} case 3: x; case 4: } }
unused: for (;;) { break; } used: for (;;) { break used; }
