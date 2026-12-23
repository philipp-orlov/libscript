interface Opts<T, R = T> { data: T; map?: (x: T) => R; onDone?(r: R): void }
declare function run<T, R = T>(o: Opts<T, R>): R;
run({ data: 1 }).foo;
run({ data: 1, map: x => `${x}` }).foo;
run({ data: 1, map: x => x.foo });
run({ data: 1, map: x => "a", onDone: r => r.foo });
run({ data: 1, onDone: r => r.foo });
run<string>({ data: 1 });
run<string, number>({ data: "a", map: x => x });
run({ map: (x: number) => x });
const o: Opts<string> = { data: "a", map: x => 1 };
