function a(x, y?, ...z) { }
const b = (x) => x;
const c = { m(x) { }, set p(v) { }, n: function (q) { } };
class D { constructor(x, public y) { } m({ a, b: [c] }, [d]) { } set s(v) { } }
function e({ x }) { }
function f([x, , y]) { }
function g({ x = 1, ...r }) { r.foo; }
type H = (x, string) => void;
interface I { (x): void; m(x); p }
declare function j(x);
declare var k, l;
let m; m = 1; m.foo; function n() { return m; }
let o = []; function p() { return o; }
var q = null, r2 = undefined;
