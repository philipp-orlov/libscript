class Builder<T extends object = {}> {
  private constructor(private v: T) {}
  static create() { return new Builder({}); }
  with<K extends string, V>(k: K, v: V): Builder<T & Record<K, V>> { return new Builder({ ...this.v, [k]: v } as T & Record<K, V>); }
  build(): T { return this.v; }
}
const o = Builder.create().with("a", 1).with("b", "s").build();
o.a.foo;
o.b.foo;
o.c;
const p: { a: string } = o;
new Builder({});
type Fluent<K extends string> = { [P in K]: (x: number) => Fluent<Exclude<K, P>> };
declare const fl: Fluent<"x" | "y">;
fl.x(1).y(2);
fl.x(1).x(2);
fl.x("s");
