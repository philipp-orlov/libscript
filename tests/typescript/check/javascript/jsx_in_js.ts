// @allowJs: true
// @checkJs: true
// @jsx: preserve
// @filename: react.d.ts
declare namespace JSX { interface Element { e: 1 } interface IntrinsicElements { div: { id?: string; onClick?: (e: number) => void } } interface ElementAttributesProperty { props: {} } }
// @filename: comp.jsx
/** @param {{ name: string, n?: number }} props */
export function Comp(props) { props.zz; return <div id={1} onClick={e => e.zz}>{props.name}</div>; }
/** @type {(p: { a: number }) => JSX.Element} */ export const C2 = ({ a }) => { a.zz; return <div />; };
export const x = <Comp />; export const y = <Comp name="a" n="s" />; const z = <C2 a="s" />; <span />; <Unknown />;
function C3({ q, w = 1 }) { return <div nope="1" />; } <C3 q={1} />; <C3 />;
// @filename: nojsx.js
export const j = <div id={2} />;
// @filename: main.ts
import { Comp, x } from "./comp"; import { j } from "./nojsx"; Comp({}); x.e.zz; j.e.zz;
