// @allowUnreachableCode: false
function f() { return 1; console.log("x"); }
function g() { throw 1; let a = 1; a; function hoisted() {} var v; type T = 1; }
function h() { while (true) {} f(); }
function i() { for (;;) { break; f(); } return; }
function fail(): never { throw 1; } function j() { fail(); f(); }
const failArrow = (): never => { throw 1; }; function k() { failArrow(); f(); }
const failTyped: () => never = failArrow; function l() { failTyped(); f(); }
function m(x: 1 | 2) { switch (x) { case 1: return; case 2: return; } f(); }
function n() { if (true) return; f(); } function o() { if (false) { f(); } do { continue; f(); } while (false); }
function p() { try { return; } finally { f(); } f(); } class K { m() { return; this.m(); } }
lab: while (f()) { continue lab; } unused: while (f()) {}
