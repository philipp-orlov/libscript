new.target;
function f() { new.target; const a = () => new.target; new.foo; }
class A { x = new.target; static { new.target; } m() { return new.target?.name; } constructor() { new.target.bar; } }
const g = () => new.target;
new.target = 1;
const o = { m() { new.target; }, get x() { return new.target; } };
import.meta;
import.foo;
