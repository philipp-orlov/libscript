// @noUnusedParameters: true
const h = (x: any): x is number => true;
const r: 1 = h;
const h2 = { m(x: any): x is number { return true;
} };
const r2: 1 = h2;
const h3 = function (x: any): x is number { return true;
};
const r3: 1 = h3;
const r4: 1 = h2.m;
function ff(x: any): x is number { return true;
}
const r5: 1 = { ff };
h3.foo;
const h4 = (x: any): x is number => true;
h4.foo;
const h5 = (x: any): x is number => true;
h5(1).foo;
const h6 = (x: any): x is number => true;
const r6: typeof h6 = 1;
function outer(x: any): x is string { const h7: 1 = outer;
return true;
}
class D { m(x: any): x is string { const h7: 1 = this.m;
return true;
} }
const h8 = (x: any): x is number => { const z: 1 = h8;
return true;
}
