// @jsx: preserve
declare namespace JSX { interface Element { e: 1 } interface ElementClass { render(): Element } interface ElementAttributesProperty { props: {} } interface IntrinsicElements { div: {} } type LibraryManagedAttributes<C, P> = C extends { defaultProps: infer D } ? Omit<P, keyof D> & Partial<Pick<P, keyof D & keyof P>> : P; interface IntrinsicClassAttributes<T> { ref?: (x: T) => void } }
class A { constructor(public props: { a: string; b: number }) { } static defaultProps = { b: 1 }; render() { return <div />; } extra = "x"; }
<A a="x" />;
<A a="x" b={2} />;
<A b={2} />;
<A a={1} />;
<A a="x" b="y" />;
<A a="x" ref={x => x.extra.foo} />;
<A a="x" ref={1} />;
<A a="x" c={1} />;
new A({ a: "x", b: 1 }).render().e.foo;
