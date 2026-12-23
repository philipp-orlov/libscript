// @jsx: preserve
declare namespace JSX { interface Element { } interface ElementChildrenAttribute { children: {} } interface IntrinsicElements { a: { href: string; children?: unknown }; button: { disabled?: boolean; onClick?: (e: { x: number }) => void; children?: unknown } } }
type Tag = keyof JSX.IntrinsicElements;
declare function Poly<T extends Tag = "button">(p: { as?: T } & JSX.IntrinsicElements[T]): JSX.Element;
<Poly />;
<Poly disabled />;
<Poly href="x" />;
<Poly as="a" href="x" />;
<Poly as="a" />;
<Poly as="a" href={1} />;
<Poly as="a" href="x" disabled />;
<Poly as="b" />;
<Poly onClick={e => e.x.foo} />;
<Poly<"a"> href="x">text</Poly>;
