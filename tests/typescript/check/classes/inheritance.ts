class Base {
  constructor(public name: string, protected age: number, private secret = 1) {}
  greet(x: string): string { return x + this.name; }
  static create() { return new Base("a", 1); }
  get g() { return 1; }
  prop = 1;
  method() {}
}
class Derived extends Base {
  constructor() { this.name; super("a"); this.age; this.secret; }
  greet(x: number): string { return super.greet("a") + super.prop; }
  static create() { return 1; }
  get prop() { return 1; }
  method = () => {};
  g = 2;
}
class NoCtor extends Base {}
new NoCtor("a");
new NoCtor("a", 1).age;
new NoCtor("a", 1).secret;
class Priv extends Base { private secret = 2; name = 3; protected greet() { return ""; } }
class Late extends Base { constructor() { } }
class Late2 extends Base { x = 1; constructor() { console.log("before"); super("a", 1); } }
class Bad extends 1 {}
class Bad2 extends undefinedThing {}
class Bad3 extends (null as any as { a: 1 }) {}
class Null extends null {}
