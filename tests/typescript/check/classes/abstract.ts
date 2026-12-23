abstract class Shape {
  abstract area(): number;
  abstract readonly name: string;
  abstract get size(): number;
  protected abstract hidden(): void;
  describe() { return this.name + this.area(); }
  constructor() { this.name; this.area(); }
}
new Shape();
class Sq extends Shape { area() { return 1; } }
class Ok extends Shape { name = "ok"; get size() { return 1; } area() { return 1; } protected hidden() { super.hidden(); } }
new Ok().describe().foo;
abstract class Mid extends Shape { area() { return super.area(); } }
class End extends Mid { name = "e"; }
class End2 extends Mid { name = 1; get size() { return "s"; } hidden() {} }
const ctors: (typeof Shape)[] = [Ok, Sq];
new ctors[0]();
function make(c: new () => Shape) { return new c(); }
make(Shape); make(Ok);
const Anon = class extends Shape { name = "x"; };
let s: Shape = { area() { return 1; }, name: "x", size: 1, describe() { return ""; } };
class NotAbstract { abstract x: number; abstract m(): void; }
