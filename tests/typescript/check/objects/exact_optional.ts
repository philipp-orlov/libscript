// @exactOptionalPropertyTypes: true
interface O { a?: number; b?: string | undefined }
const o1: O = { a: undefined };
const o2: O = { b: undefined };
declare let v: number | undefined;
const o3: O = { a: v };
declare let o: O;
o.a = undefined;
o.b = undefined;
o.a = 1;
const n: number = o.a;
const p: { a?: number | undefined } = o;
const q: { a?: number } = p;
delete o.a;
const t: [number, string?] = [1, undefined];
const r: Required<O> = { a: 1, b: undefined };
const s: Partial<{ z: 1 }> = { z: undefined };
if ("a" in o) { const k: number = o.a; }
