function a(x: string | number | boolean | null | undefined | object | symbol | bigint | (() => void)) {
  if (typeof x === "string") { x.length; x.toFixed(); }
  else if (typeof x === "number") { x.toFixed(); x.length; }
  else if (typeof x === "object") { x.toString(); const n: null = x; }
  else if (typeof x === "function") { x(); x.foo; }
  else if (typeof x === "undefined") { const u: undefined = x; x.y; }
  else if (typeof x === "symbol") { x.description?.length; }
  else { const n: never = x; }
}
function b(x: unknown) {
  if (typeof x === "object") { x.foo; if (x) { x.foo; } }
  if (typeof x === "function") { x(); x.foo; }
  if (typeof x !== "string") { x.length; return; }
  x.length; x.foo;
}
function c<T extends string | number>(x: T) { if (typeof x === "string") { x.length; const n: number = x; } else { x.toFixed(); } }
function d(x: { k: string | number }) { if (typeof x.k === "string") { x.k.length; (() => x.k.length)(); } x.k.length; }
function e(x: any) { if (typeof x === "string") { x.foo; } if (typeof x === "object") { x.foo; } }
function f(x: string | number) { const isS = typeof x === "string"; if (isS) { x.length; } else { x.length; } }
function g(x: string | string[]) { switch (typeof x) { case "string": x.push("a"); break; case "object": x.push("a"); break; default: x.foo; } }
