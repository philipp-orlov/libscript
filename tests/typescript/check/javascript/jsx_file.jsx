// @checkJs: true
// @jsx: preserve
/** @param {{ name: string, n?: number }} p */ function A({ name, n }) { return <div>{name.foo}</div>; }
const a = <A />;
const b = <A name={1} />; const c = <A name="x" n="1" />;
const d = <missing.x />;
<B />;
