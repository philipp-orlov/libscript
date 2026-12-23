async function a(): Promise<number> { return "x"; }
async function b(): number { return 1; }
async function c(): Promise<void> { return 1; }
async function d(): Promise<string> { }
function* e(): Generator<number, string, boolean> { const x = yield 1; x.foo; yield "a"; return 1; }
function* f(): number { yield 1; }
function* g(): Iterable<string> { yield 1; }
async function* h(): AsyncGenerator<number> { yield "a"; yield Promise.resolve(1); }
async function* i(): Generator<number> { yield 1; }
const j = async (x: number) => x; j(1).foo; (await j(1)).foo;
const k: () => Promise<string> = async () => 1;
const l: () => Generator<string> = function* () { yield 1; };
export { };
