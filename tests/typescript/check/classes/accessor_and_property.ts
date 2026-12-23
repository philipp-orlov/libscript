class PropertyFirst { a: string; get a() { return 1; } }
new PropertyFirst().a.foo;
class AccessorFirst { get a() { return 1; } a: string; }
new AccessorFirst().a.foo;
class NoType { get a() { return 1; } a }
class Initialized { a = "x"; get a() { return 1; } }
class Setter { a: string = ""; set a(v: number) { } }
new Setter().a = "x";
new Setter().a = true;
class Both { a?: string; set a(v: number) { } get a(): 1 { return 1; } }
new Both().a = 5;
class Static { static a; static get a() { return 1; } }
interface I { a: string; get a(): 1; }
declare const i: I;
i.a.foo;
