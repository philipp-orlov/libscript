// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function T(p: { t: "a&b" | "x\"y"; children?: "a b" }): JSX.Element;
<T t="a&amp;b" />;
<T t="a&b" />;
<T t="x&quot;y" />;
<T t="a&#38;b" />;
<T t='x\"y' />;
<T t="a&b">a b</T>;
<T t="a&b"> a b </T>;
<T t="a&b">
  a b
</T>;
<T t="a&b">a&nbsp;b</T>;
<T t="a&b">{"a b"}</T>;
