// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function A(p: { a: string; b?: number }): JSX.Element;
declare const p: { a: string; b: number };
declare const q: { a?: string };
declare const r: { a: number; c: 1 };
declare const u: { a: string } | { b: 1 };
declare const an: any;
<A {...p} />;
<A {...q} />;
<A {...q} a="x" />;
<A a="x" {...q} />;
<A a="x" {...p} />;
<A {...r} />;
<A {...r} a="x" />;
<A {...u} />;
<A {...an} />;
<A {...an} b="x" />;
<A {...null} a="x" />;
<A {...1} a="x" />;
<A {...p} b="x" />;
<A {...p} {...r} />;
<div {...p} id={1} />;
function G<T extends { a: string }>(t: T) { return <A {...t} b={1} />; }
function H<T>(t: T) { return <A {...t} />; }
