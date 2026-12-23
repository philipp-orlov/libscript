type Msg = { kind: "text"; body: string } | { kind: "num"; body: number } | { kind: "none"; body?: undefined };
function a({ kind, body }: Msg) {
  if (kind === "text") body.foo;
  else if (kind === "num") body.foo;
  else body.foo;
}
function b(m: Msg) {
  const { kind, body } = m;
  switch (kind) {
    case "text": body.length; m.body.length; break;
    case "num": body.length; break;
  }
  let { kind: k2, body: b2 } = m;
  if (k2 === "text") b2.length;
}
type Args = [ok: true, value: number] | [ok: false, error: Error];
const cb: (...args: Args) => void = (ok, v) => { if (ok) v.foo; else v.foo; };
function c(...[ok, v]: Args) { if (!ok) { v.message; v.toFixed(); } }
declare const t: Args;
const [ok, val] = t;
if (ok) val.toFixed(); else val.toFixed();
