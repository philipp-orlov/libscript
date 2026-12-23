// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
declare function Box(p: { children: JSX.Element | JSX.Element[] | null | false }): JSX.Element;
declare const on: boolean; declare const xs: string[];
const a = <Box>{on && <div />}</Box>;
const b = <Box>{on ? <div /> : null}</Box>;
const c = <Box>{xs.map(x => <span>{x.foo}</span>)}</Box>;
const d = <Box>{xs.length}</Box>;
const e = <Box>{xs}</Box>;
const f = <Box>{undefined}</Box>;
const g: string = <div />;
const h: JSX.Element[] = [<div />, 1];
const i = on ? <div /> : "x"; i.foo;
function k() { return on && <div />; } const l: JSX.Element = k();
