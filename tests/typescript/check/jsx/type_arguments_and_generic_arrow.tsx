// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
const f = <T,>(x: T) => x;
const g = <T extends unknown>(x: T) => x;
f(1).foo;
g("a").foo;
const h = <T extends {}>(p: { v: T }) => <div>{p.v.foo}</div>;
<h />;
const H = h;
<H v={1} />; <H<string> v={1} />;
const cast = <any>f;</any>;
