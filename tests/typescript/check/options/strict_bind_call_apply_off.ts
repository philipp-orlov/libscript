// @strictBindCallApply: false
function f(a: number) { return a; } f.call(null, "s"); f.apply(null, ["s", 1]).foo; f.bind(null)("s").foo; f.call();
