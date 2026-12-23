{ function inner() { return 1; } inner(); }
inner();
if (true) { var v = 1; let l = 2; const c = 3; } v.foo; l; c;
function outer() { const x = 1; { const x = "a"; x.foo; } x.foo; for (let x = true; ;) { x.foo; } }
function shadow(a: string) { let a = 1; var b = a; }
function shadow2(a: string) { var a = 1; }
for (let i = 0; i < 1; i++) { } i;
try { let t = 1; } catch (e) { let e = 1; var e2 = e; } t; e2;
const named = function me() { me.foo; return me; }; me;
class K { static k = K; }
let u = u2;
let u2 = 1;
arguments;
function args() { arguments[0].foo; arguments = 1; const g = () => arguments; }
