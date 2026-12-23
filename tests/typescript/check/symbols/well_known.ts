class A {
  [Symbol.toStringTag] = 1;
  [Symbol.toPrimitive](hint: "number") { return 1; }
  *[Symbol.iterator]() { yield 1; }
  static [Symbol.species]: 1;
  [Symbol.nope] = 1;
}
for (const x of new A()) x.foo;
new A()[Symbol.toStringTag].foo;
new A()[Symbol.asyncIterator];
Symbol.iterator.foo;
Symbol.iterator.description.foo;
const s: symbol = Symbol.iterator;
const t: typeof Symbol.iterator = Symbol();
const u: unique symbol = Symbol();
let v: unique symbol = Symbol();
const w = { [u]: 1, [s]: 2 };
w[u].foo;
w[s];
w[t];
Symbol.for("x").foo;
Symbol.keyFor("x");
new Symbol();
Symbol() + "";
`${Symbol()}`;
const o: { [k: symbol]: number } = { [u]: "x" };
o[Symbol()].foo;
