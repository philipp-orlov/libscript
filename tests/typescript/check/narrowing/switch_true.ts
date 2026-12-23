function f(x: string | number | null) {
  switch (true) {
    case typeof x === "string": x.foo; break;
    case typeof x === "number": x.foo; break;
    default: x.foo;
  }
}
function g(x: unknown) {
  switch (typeof x) {
    case "string": x.foo; break;
    case "number": case "bigint": x.foo; break;
    case "object": x.foo; break;
    case "function": x(); x.foo; break;
    case "strng": break;
    default: x.foo;
  }
}
