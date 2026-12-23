const a = {
  v: 1,
  m() { return this.v.foo; },
  n: () => this.v,
  get g() { return this.v; },
  set s(x: string) { this.v = x; },
  f: function () { this.w; },
  nested: { k() { this.v; } },
};
a.g = 1;
a.s = 2;
const s: number = a.s;
a.m(1);
const b: { x: number; m(this: { y: 1 }): void } & ThisType<{ z: string }> = { x: 1, m() { this.y.foo; } };
declare function mk<D, M>(o: { data: D; methods: M & ThisType<D & M> }): D & M;
const c = mk({ data: { p: 1 }, methods: { up() { this.p.foo; this.up(); this.q; } } });
c.up(); c.p.foo; c.r;
