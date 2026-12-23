// @jsx: preserve
declare namespace JSX {
  interface Element { __el: 1 }
  interface ElementClass { render(): Element }
  interface ElementAttributesProperty { props: {} }
  interface ElementChildrenAttribute { children: {} }
  interface IntrinsicAttributes { key?: string | number }
  interface IntrinsicElements { div: { id?: string; tabIndex?: number; onClick?: (e: { x: number }) => void; children?: any }; span: { title: string; children?: string }; br: {} }
}
namespace UI { export function Button(p: { t: string }): JSX.Element { return <div />; } export const nested = { Deep: (p: { d: 1 }) => <div /> }; export const lower = (p: { l: 1 }) => <div />; }
<UI.Button t="a" />;
<UI.Button t={1} />;
<UI.nested.Deep d={1} />;
<UI.nested.Deep d={2} />;
<UI.lower l={1} />;
<UI.Missing />;
<UI />;
<Nope />;
<nope />;
<Nope.x />;
class K { C = (p: { c: 1 }) => <div />; r() { return <this.C c={2} />; } q() { return <this.Z />; } }
const m = { c: (p: {}) => <div /> }; <m.c />; <m.c x={1} />;
const frag = <><UI.Button t="a" /></>; frag.foo;
const nul = null; <nul />; const X = null; <X />; const Y: ((p: {}) => JSX.Element) | undefined = undefined; <Y />;
