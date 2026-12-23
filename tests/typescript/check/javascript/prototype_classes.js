// @checkJs: true
function Point(x, y) { this.x = x; this.y = y; if (!(this instanceof Point)) return new Point(x, y); } Point.prototype.len = function () { return this.x.foo + this.none; };
Point.origin = new Point(0, 0);
Point.origin.len().foo;
new Point(1).x;
new Point(1, 2).len(1);
new Point(1, 2).z;
/** @constructor @param {string} n */ function Named(n) { this.n = n; } Named.prototype = { get() { return this.n; }, k: 1 };
new Named("a").n.foo;
new Named(1);
new Named("a").get().foo;
Named("a");
/** @class */ function Old() { this.a = 1; }
class New extends Old { constructor() { super(); this.a.foo; this.b = "x"; } }
new New().b.foo;
Object.defineProperty(Old, "z", { value: 1 });
Old.z;
var ns = ns || {};
ns.sub = {};
ns.sub.f = function () { return 1; };
ns.sub.f().foo;
ns.sub.g;
ns.K = class { m() { return "a"; } };
new ns.K().m().foo;
