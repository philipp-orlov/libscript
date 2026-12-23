namespace A { export import D = B.C;
import E = B2.C;
export import F = B3;
}
export import G = Z.Y;
import H = Z2;
H;
import I = Z3.X;
I.x;
let i: I.T;
namespace M { export const m = 1;
}
import J = M.n;
J;
export import K = M.n;
import L = M;
export import N = L.n;
import type O = Z.X;
