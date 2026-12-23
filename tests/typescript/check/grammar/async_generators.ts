function a() { await 1; }
function b() { yield 1; }
async function c(x = await 1) {}
function* d(x = yield 1) {}
const e = () => { await Promise.resolve(); };
async function f() { const g = () => await 1; }
function h() { for await (const x of []) {} }
class A {
  async constructor() {}
  *constructor2() { yield 1; }
  async get x() { return 1; }
  static { await 1; }
  p = await 1;
}
async function ok() { for await (const x of [Promise.resolve(1)]) { x.toFixed(); } }
async function* both() { yield await 1; }
