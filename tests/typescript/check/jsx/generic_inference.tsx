// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function List<T>(p: { items: T[]; render: (x: T) => JSX.Element; key2?: keyof T }): JSX.Element;
<List items={[1, 2]} render={x => <div>{x.foo}</div>} />;
<List items={[{ a: 1 }]} render={x => <div>{x.a.foo}</div>} key2="a" />;
<List items={[{ a: 1 }]} render={x => <div />} key2="b" />;
<List<string> items={[1]} render={x => <div />} />;
<List<string> items={["a"]} render={x => <div>{x.foo}</div>} />;
<List items={1} render={x => <div />} />;
<List render={x => <div>{x.foo}</div>} items={["a"]} />;
declare function Sel<K extends string>(p: { value: K; options: Record<K, string>; onChange(v: K): void }): JSX.Element;
<Sel value="a" options={{ a: "A" }} onChange={v => v.foo} />;
<Sel value="a" options={{ b: "B" }} onChange={v => v} />;
declare function Ch<T>(p: { v: T; children: (x: T) => JSX.Element }): JSX.Element;
<Ch v={{ q: 1 }}>{x => <div>{x.q.foo}</div>}</Ch>;
<Ch v="s">{(x: number) => <div />}</Ch>;
declare function Wrap<P extends object>(C: (p: P) => JSX.Element): (p: P & { w: 1 }) => JSX.Element;
const W = Wrap((p: { a: string }) => <div />);
<W a="x" w={1} />; <W a="x" />;
