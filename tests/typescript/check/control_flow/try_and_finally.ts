// @allowUnreachableCode: false
function a() { let x: number; try { x = 1; } catch { } return x; }
function b() { let x: number; try { x = 1; } catch { x = 2; } return x; }
function c() { let x: number; try { throw 1; } finally { x = 1; } return x; }
function d() { let x: number; try { } finally { x = 1; } return x; }
function e(): number { try { return 1; } catch { } }
function f(): number { try { return 1; } catch (e) { throw e; } }
function g(): number { try { } finally { return 1; } }
function h(s: string | null) { try { if (!s) throw 1; } catch { s; return; } s.length; }
function i(s: string | null) { try { s = "a"; } catch { s.foo; } finally { s.foo; } s.foo; }
function j() { while (true) { try { break; } finally { } } return 1; }
function k() { try { return 1; } finally { console.log(); } console.log(); }
function l() { let v: string | number = 1; try { v = "a"; v.foo; } finally { v.foo; } }
