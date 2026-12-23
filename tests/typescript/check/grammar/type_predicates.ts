function b(x: unknown): y is string { return true; }
function c({ x }: any): x is string { return true; }
function d(...x: unknown[]): x is string { return true; }
type E = (x: unknown) => asserts x;
type F = (x: unknown) => asserts x is string;
interface G { is(): this is string; f: this is string }
function h(): this is string { return true; }
class I { constructor(x: unknown): x is string { } get y(): this is string { return true; } }
