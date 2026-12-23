// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
const S = (p: { children: "a" | "b" }) => <br />; <S>a</S>; <S>c</S>; <S>
  a
</S>;
const T = (p: { children: [string, JSX.Element] }) => <br />;
<T>x<br /></T>;
<T><br />x</T>;
const O = (p: { children?: string }) => <br />;
<O>{undefined}</O>;
<O>{1}</O>;
<O> </O>;
<O>
</O>; <O>{}</O>; const N = (p: { children: number }) => <br />; <N>{1}</N>; <N>1</N>; <N> {1} </N>;
