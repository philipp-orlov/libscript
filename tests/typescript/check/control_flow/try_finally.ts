function a() { let x: string | number = 1; try { x = "a"; if (x.length) throw 1; x = 2; } catch { x.length; } finally { x.foo; } x.foo; }
function b(): number { try { return 1; } catch { } }
function c(): number { try { throw 1; } catch { return 1; } finally { } }
function d(): number { try { } finally { return 1; } }
function e() { let x: string; try { x = f(); } catch (e) { return; } x.length; } function f(): string { throw 1; }
function g() { let x: string | null = null; try { x = "a"; } finally { if (x) x.foo; } }
function h() { for (const x of [1, null]) { try { if (!x) continue; x.foo; } finally { x.foo; } } }
function i(): string { while (true) { try { return "a"; } catch { continue; } } }
