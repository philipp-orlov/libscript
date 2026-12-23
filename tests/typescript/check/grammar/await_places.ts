export { };
function f() { await 1; for await (const x of []) { } }
const g = () => { await 1; };
class A { x = await 1; static { await 1; } m(a = await 1) { } }
await 1;
async function h(a = await 1) { const b = () => await 2; }
namespace N { await 1; }
async function* i() { yield await 1; }
