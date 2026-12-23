// @jsx: react-jsx
// @jsxImportSource: my-jsx
// @filename: node_modules/my-jsx/jsx-runtime.d.ts
export namespace JSX { type Element = string; interface IntrinsicElements { foo: { a: 1 }; [k: string]: { b?: 2 } } }
// @filename: a.tsx
const a: number = <foo a={1} />; <foo a={2} />; <bar b={2} />; <bar b={3} />; const C = () => 1; <C />;
// @filename: b.tsx
/** @jsxImportSource other */
<foo a={1} />; export {};
