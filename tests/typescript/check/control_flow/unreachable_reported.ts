// @allowUnreachableCode: false
function a() { return 1; a(); const x = 1; }
function b() { throw 1; function hoisted() { } var v; type T = 1; interface I { } b(); }
function c() { while (true) { } c(); }
function d() { for (;;) { break; d(); } d(); }
function e(x: 1 | 2) { switch (x) { case 1: return; e(1); case 2: return; } e(1); }
function f() { if (true) { return; } else { f(); } f(); }
function g() { try { return; } finally { } g(); }
function h() { l: for (;;) { continue l; h(); } }
function i(): never { throw 1; } function j() { i(); j(); } function k() { if (false) k(); }
