// @checkJs: true
// @noImplicitAny: false
function f(a, { b, c }, [d], ...e) { return a + b + c + d + e; } f(); f(1, {}, []); f(1, { b: 1, c: 2 }, [1], 1); const g = x => x.foo; g(); g(1); const o = { m(p) { return p; } }; o.m(); o.m(1).foo; let u; u = 1; u.foo; const arr = []; arr.push(1); arr[0].foo; var cb = function (err, data) { if (err) throw err; data.x; }; cb(null); cb(null, 1, 2); class A { constructor(a, b) { this.a = a; } } new A(); new A(1); /** @param {string} s */ function h(s, t) { } h(); h("a"); h(1);
