// @jsx: react
// @jsxFactory: h
// @jsxFragmentFactory: Frag
// @filename: a.tsx
export {};
declare function h(...a: any[]): any;
declare namespace h { namespace JSX { interface IntrinsicElements { p: { x?: 1 } } } } <p x={1} />; <p x={2} />;
<q />;
<></>;
// @filename: b.tsx
/** @jsx mk */ export {}; <p />;
