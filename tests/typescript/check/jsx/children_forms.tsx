// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function One(p: { children: JSX.Element }): JSX.Element;
declare function Many(p: { children: JSX.Element[] }): JSX.Element;
declare function Str(p: { children: string }): JSX.Element;
declare function Fn(p: { children: (x: number) => JSX.Element }): JSX.Element;
declare function Opt(p: { children?: JSX.Element | string }): JSX.Element;
declare function No(p: { a?: 1 }): JSX.Element;
declare function Tup(p: { children: [JSX.Element, string] }): JSX.Element;
<One><div /></One>;
<One><div /><div /></One>;
<One>text</One>;
<One></One>;
<One>{ }</One>;
<One children={<div />} />;
<One children={<div />}><div /></One>;
<Many><div /><div /></Many>;
<Many><div /></Many>;
<Many>{[<div />]}</Many>;
<Str>text</Str>;
<Str>{"a"}</Str>;
<Str>a {1}</Str>;
<Str>{1}</Str>;
<Fn>{x => <div>{x.foo}</div>}</Fn>;
<Fn>{x => 1}</Fn>;
<Fn> {x => <div />} </Fn>;
<Opt />;
<Opt>a</Opt>;
<No><div /></No>;
<Tup><div />{"a"}</Tup>;
<Tup><div /><div /></Tup>;
