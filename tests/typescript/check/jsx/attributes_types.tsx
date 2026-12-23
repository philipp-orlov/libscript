// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function A(p: { s: string; n?: number; b?: boolean; f?: (x: string) => void; u?: "x" | "y"; o?: { k: 1 } }): JSX.Element;
<A s="a" />;
<A s='a' n={1} b />;
<A s={1} />;
<A s="a" n="1" />;
<A s="a" b="true" />;
<A s="a" b={false} f={x => x.foo} />;
<A s="a" u="z" />;
<A s="a" u={"x"} o={{ k: 2 }} />;
<A s="a" o={{ k: 1, z: 1 }} />;
<A />;
<A S="a" />;
<A s="a" extra />;
<A s="a" extra-dash={1} />;
<A s="a" s="b" />;
<A s />;
<A s="a" f={() => 1} n={undefined} />;
<A s="a" f={(x, y) => 1} />;
<A s={"a" as string | undefined} />;
<A {...{ s: "a" }} />;
<A {...{ s: 1 }} />;
