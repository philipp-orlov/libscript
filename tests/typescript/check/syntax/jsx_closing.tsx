declare namespace JSX { interface IntrinsicElements { [k: string]: any } }
const a = <div><span></div>;
const b = <div></span>;
const c = <></div>;
const d = <a>{1}{}{...[1]}</a>;
const e = <a>></a>;
const f = <a>}</a>;
const g = <a {b} />;
