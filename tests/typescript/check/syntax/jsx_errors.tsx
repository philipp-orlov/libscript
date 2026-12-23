declare namespace JSX { interface IntrinsicElements { [k: string]: any } }
const a = <div>;
const b = 1;
const c = <a></b>;
const d = <a b=1 />;
const e = <a /><b />;
