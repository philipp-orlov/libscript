interface Big { a: 1; b: 2; c: 3; d: 4; e: 5; f: 6; g?: 7 }
const a: Big = {};
const b: Big = { a: 1, b: 2, c: 3, d: 4, e: 5 };
const c: Big = { a: 1, b: 2, c: 3 };
const d: Big = { a: 1 } as { a: 1 };
const e: Big[] = [{}];
const f: { x: Big } = { x: { a: 1 } };
function g(): Big { return { a: 1, b: 2 }; }
class K implements Big { a = 1 as const; }
const h: { new(): Big; k: 1 } = K;
const i: Date = {};
const j: string[] = {};
const l: Map<string, number> = new Set<string>();
const m: () => void = {};
const n: { (): void; p: 1 } = () => { };
