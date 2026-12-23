// @strictBuiltinIteratorReturn: false
const r = [1].values().next();
r.value.foo;
const m = new Map([["a", 1]]).keys().next().value;
m.foo;
if (r.done) r.value.foo;
