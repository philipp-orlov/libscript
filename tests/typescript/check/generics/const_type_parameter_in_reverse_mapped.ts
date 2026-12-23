declare const route: <const V>(r: { readonly [R in keyof V]: { mw: () => V[R]; up: (r: V[R]) => void } }) => V;
const r1: null = route({ ex: { mw: () => "text", up: (r) => { const v: "text" = r; } } });
declare const single: <const V>(r: { mw: () => V; up: (r: V) => void }) => V;
const r2: null = single({ mw: () => "text", up: (r) => { const v: "text" = r; } });
declare const plain: <const V>(r: { [R in keyof V]: () => V[R] }) => V;
const r3: null = plain({ mw: () => "text" });
