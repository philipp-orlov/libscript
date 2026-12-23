let s: string = 1;
let n: number = "1";
let b: boolean = 1;
let u: undefined = null;
let v: void = null;
let nn: null = undefined;
let ne: never = 1;
let o: object = 1;
let O: Object = null;
let e: {} = undefined;
let unk: unknown = 1; s = unk; unk.x; unk(); new unk(); unk + 1;
let sy: symbol = "s";
let bi: bigint = 1;
let bn: number = 1n;
let S: String = "s"; s = S;
let N: Number = 1; n = N;
let B: Boolean = true; b = B;
let F: Function = () => 1; let fn: () => void = F;
let sn: string | null = null; s = sn;
let su: string | undefined; s = su;
let an: any = 1; ne = an; s = an;
function f<T>(t: T) { s = t; t = s; let o: {} = t; let u: unknown = t; t = null; t = undefined; let p: T | null = null; t = p; }
function g<T extends string>(t: T) { s = t; t = "a"; t = s; n = t; }
