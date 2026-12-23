// @filename: l.ts
export enum L { MAIN = 'main', AUDIO = 'audio' }
// @filename: t.ts
import type { L } from './l';
export type S = { [L.MAIN]: string; [L.AUDIO]?: Date };
// @filename: a.ts
import type { S } from './t';
declare const p: S;
let q: { x: 1 } = { ...p };
namespace M { export enum E { A = 'a', B = 2 } enum H { C = 'c' } export const z = { [E.A]: 1, [H.C]: 2, [E.B]: 3 }; }
q = M.z;
q = { ...M.z };
function f() { enum E { A = 'a' } return { [E.A]: 1 }; }
q = f();
// @filename: b.ts
import { L as K } from './l';
import type { S } from './t';
declare const p: S;
let q: { x: 1 } = { ...p };
declare const r: Record<K, 1>;
q = { ...r };
