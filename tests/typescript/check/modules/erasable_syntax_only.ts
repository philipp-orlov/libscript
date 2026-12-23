// @erasableSyntaxOnly: true
enum E { A }
declare enum DE { A }
namespace N { export const x = 1; }
namespace T { export type X = 1; }
declare namespace D { const x: 1; }
class A { constructor(private x: number, public readonly y = 1) {} m<T>(x?: T): this is A { return true; } declare z: number; }
const a = <number>(1 as unknown);
const b = 1 as number; const c = 1!; const d = {} satisfies object;
abstract class B { abstract x: number; private y = 1; }
import fs = N.x; export = a; interface I {} type U = 1;
