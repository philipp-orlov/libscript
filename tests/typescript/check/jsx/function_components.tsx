// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
interface P { name: string; age?: number; cb?: (x: number) => string }
function A(p: P): JSX.Element { return <div>{p.name.foo}</div>; }
<A name="x" />;
<A />;
<A name={1} />; <A name="x" agee={1} />;
<A name="x" age="1" />;
<A name="x" cb={x => x} />; <A name="x">child</A>;
<A {...{ name: "x" }} />; <A {...{ nme: "x" }} />;
const B = ({ children }: { children: string }) => <br />;
<B>text</B>; <B><br /></B>; <B>{"a"}{"b"}</B>; <B />; <B children="x" />; <B children="x">y</B>;
const C = (p: { children: JSX.Element[] }) => <br />; <C><br /></C>; <C><br /><br /></C>; <C>a<br /></C>;
const D = (p: { children: (x: number) => JSX.Element }) => <br />; <D>{x => <div tabIndex={x.foo} />}</D>; <D>{x => x}</D>; <D>{() => <br />}{() => <br />}</D>;
const E = () => 1;
<E />;
const F = "div";
<F />;
const G = null;
<G />;
const H = (): JSX.Element | null => null;
<H />;
<H x={1} />; <Missing />;
<A.B />;
const NS = { A };
<NS.A name="" />;
<NS.Z />;
let any1: any;
<any1.foo bar={1} />; const two = (a: {}, b: {}) => <br />;
const Two = two;
<Two />;
const Three = (a: {}, b: {}, c: 1) => <br />;
<Three />;
