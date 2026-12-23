declare const xs: (string | null)[];
xs.filter(x => x != null)[0].foo;
xs.filter((x): x is string => x !== null)[0].foo;
xs.filter(x => !!x)[0].foo;
xs.filter(x => typeof x === "string").map(x => x.foo);
xs.filter(x => x && x.length > 1)[0].foo;
if (xs.every(x => x !== null)) xs[0].foo;
if (xs.every(x => typeof x === "string")) xs.map(x => x.foo);
const isStr = (x: unknown) => typeof x === "string";
const f = xs.find(isStr);
f.length;
f?.foo;
if (Array.isArray(xs[0])) xs[0].foo;
function g(x: string | string[] | readonly number[]) { if (Array.isArray(x)) x.foo; else x.foo; }
