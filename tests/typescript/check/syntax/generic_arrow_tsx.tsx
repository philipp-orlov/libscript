declare namespace JSX { interface Element { } interface IntrinsicElements { [k: string]: any } }
const a = <T,>(x: T) => x;
const b = <T extends unknown>(x: T) => x;
const c = <T>(x: T) => x;
</T>;
const d = <string>"x";
