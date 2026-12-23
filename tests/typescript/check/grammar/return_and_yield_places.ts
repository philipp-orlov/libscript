return 1;
class A { static { return; } x = yield 1; }
yield 1;
function f() { yield 1; }
const g = () => { yield 1; };
function* h() { const a = () => { yield 1; }; yield; yield* []; }
namespace N { return 2; }
