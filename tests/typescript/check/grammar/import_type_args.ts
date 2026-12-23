type A = import(1);
type C = typeof import("./a");
type D = import("./a").X<string>;
type E = import("./a").x;
type F = import("./a").Y;
