declare const c: boolean;
function a() { return "x"; }
let a1 = a(); a1 = 1;
function b() { return c ? "x" : "y"; }
let b1 = b(); b1 = "z";
function d() { if (c) return 1; return "a"; }
let d1 = d(); d1 = false;
const e = () => ({ k: "x" }); e().k = 1;
const f = () => "x" as const; let f1 = f(); f1 = "y";
const g = (): "x" => "y";
async function h() { return "x"; } let h1 = await h(); h1 = 1;
function* i() { yield "x"; return 1; } const i1: Generator<number> = i();
export { };
