const a: () => void = () => 1;
const b: () => void = (): string => "a";
const c = a();
if (a()) { }
a() || 1;
const d: string = a();
function e(): void { return 1; }
function f(): void { return undefined; }
function g(): undefined { }
function h(): undefined { return; }
const i: () => undefined = () => { };
const j: () => string | void = () => { };
const k: () => undefined = a;
[1].forEach(x => x);
const l: (cb: () => string) => void = cb => cb();
l(() => { });
l(() => { return; });
!a();
a()?.x;
