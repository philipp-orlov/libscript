// @jsx: preserve
declare namespace JSX { type Element = string | number; type ElementType = "div" | ((p: any) => Element | null | Promise<Element>); interface IntrinsicElements { div: { id?: string }; span: {} } }
function A() { return "a"; }
function B() { return null; }
function C() { return { x: 1 }; }
async function D() { return 1; }
class E { render() { return "a"; } }
const s = "div";
const t: string = "x";
const n = 1;
<A />;
<B />;
<C />;
<D />;
<E />;
<div id="a" />;
<span />;
<s />;
<t />;
<n />;
const T = "div"; <T id={1} />;
const U = t; <U />;
const V = n; <V />;
const W: "div" | "span" = "div" as "div" | "span"; <W />;
