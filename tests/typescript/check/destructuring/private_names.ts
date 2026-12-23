class X {
  #x = 1;
  m(p: X, q: any) {
    let z, r;
    ({ #x: z } = p);
    ({ #x: z } = q);
    ({ #x: z = 2 } = p);
    ({ #none: z } = p);
    ({ #x: z });
    [{ #x: z }] = [p];
    ({ a: { #x: z } } = q);
    ({ #x: z, ...r } = p);
    for ({ #x: z } of [p]);
    const { #x: w } = p;
  }
}
