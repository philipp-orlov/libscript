// @noErrorTruncation: true
type Big = { a1: string; a2: string; a3: string; a4: string; a5: string; a6: string; a7: string; a8: string; a9: string; b1: string; b2: string; b3: string; b4: string; b5: string; b6: string; b7: string; b8: string; b9: string };
declare const b: Big;
const n: number = { ...b };
const f: number = (x: Big, y: typeof n2) => x;
const n2 = { ...b, z: { ...b } };
