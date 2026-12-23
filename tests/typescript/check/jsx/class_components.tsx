// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
class Comp<P> { props: P; constructor(p: P) { this.props = p; } render(): JSX.Element { return <br />; } }
class A extends Comp<{ a: number; b?: string }> { render() { return <div>{this.props.c}</div>; } }
<A a={1} />; <A />; <A a="1" />; <A a={1} b={1} key="k" />; <A a={1} z={1} />;
class NoRender { props = {}; } <NoRender />;
class Bad { props: { q: 1 } = { q: 1 }; render() { return 1; } } <Bad q={1} />;
class G<T> extends Comp<{ v: T; f: (t: T) => void }> {} <G v={1} f={x => x.toFixed()} />; <G<string> v={1} f={x => x} />;
<G v="a" f={x => x.toFixed()} />;
abstract class Abs extends Comp<{}> {} <Abs />; const inst = new A({ a: 1 }); <inst />; const Inst = inst; <Inst />;
