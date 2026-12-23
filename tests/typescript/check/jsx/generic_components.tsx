// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function List<T>(p: { items: T[]; render: (x: T) => JSX.Element; keyOf?: keyof T }): JSX.Element;
<List items={[1, 2]} render={x => <div tabIndex={x} />} />; <List items={["a"]} render={x => <div tabIndex={x} />} />; <List items={[{ id: 1 }]} render={x => <div tabIndex={x.idd} />} keyOf="nope" />;
<List<number> items={["a"]} render={x => <br />} />; <List<number, string> items={[]} render={x => <br />} />;
declare function Over(p: { a: string }): JSX.Element;
declare function Over(p: { b: number }): JSX.Element;
<Over a="x" />;
<Over b={1} />; <Over a={1} />;
<Over />;
declare const U: ((p: { a: 1 }) => JSX.Element) | ((p: { b: 2 }) => JSX.Element); <U a={1} />; <U a={1} b={2} />;
type Props = { kind: "a"; x: number } | { kind: "b"; y: string };
declare function V(p: Props): JSX.Element;
<V kind="a" x={1} />; <V kind="a" y="s" />;
<V kind="b" />;
<V kind="c" />;
function wrap<P extends object>(C: (p: P) => JSX.Element) { return (p: P) => <C {...p} />; } const W = wrap(V); <W kind="a" x="1" />; function bad<P>(C: (p: P) => JSX.Element, p: P) { return <C />; }
