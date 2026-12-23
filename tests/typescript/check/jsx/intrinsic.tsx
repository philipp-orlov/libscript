// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
const a = <div id="x" tabIndex={1} onClick={e => e.x.toFixed()} />;
const b = <div id={1} tabIndex="1" foo="x" data-foo={1} aria-x="y" />;
const c = <spn />;
const d = <span />;
const e = <span title="x">text</span>;
const f = <span title="x">{1}</span>;
const g = <div onClick={e => e.y} />;
const h: number = <br />;
const i = <br extra />;
const j = <div {...{ id: 1 }} />;
const k = <div {...{ id: "a" }} id="b" />;
const l = <div id="a" id="b" />;
const m = <></>;
const n = <div>{/* comment */}{...[1]}</div>;
const o = <div key={{}} />;
