interface Y {
  t: number = "s";
  readonly u?: 1 = 2;
  same: "a" = "a";
}
type Z = {
  p: string = later;
  nested: { a: 1 } = { a: 2, b: 3 };
  "quoted": 1 = 2;
};
let later = 1;
