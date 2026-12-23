let x = 1; interface x { a: 1 } type y = 1; const y = "a"; const useY: y = 2;
class C {} interface C {} type C = 1;
function f() {}
class f {}
enum E {}
class E {}
namespace N { export const a = 1; }
enum N { A }
namespace M { export const a = 1; }
class M {}
type T = 1; interface T {} type T2 = 1; class T2 {} import I = N; interface I {}
declare function g(): 1;
declare class g {}
declare function g(): 2;
function h(a: 1) { let a = 2; var b; { let b; var b; } }
function h2({ a }: any, a: any) {}
try {} catch (e) { var e = 1; let e2; }
for (let i;;) { let i; var i; } { function k() {} let k = 1; } { let m2; { var m2; } }
