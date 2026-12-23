declare const a: { b?: { c?: () => number; t?: any } } | undefined;
a?.b.c;
a?.b?.c?.();
a?.b = 1;
a?.b++;
class A {}
a?.b`x`;
delete a?.b;
[a?.b] = [1];
({ x: a?.b } = { x: 1 });
for (a?.b in {}) {}
for (a?.b of []) {}
a?.["b"]?.["c"]?.().toFixed();
a!?.b!.c!();
