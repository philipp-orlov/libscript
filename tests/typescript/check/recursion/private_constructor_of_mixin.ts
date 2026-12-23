// @strict: true
// The constructor of an intersection has no class of its own.
class Hidden {
  private constructor(readonly a: string) {}
}
class Guarded {
  protected constructor(readonly a: string) {}
}
declare const mixed: { new (): { b: number } } & typeof Hidden;
declare const guarded: typeof Guarded & { extra: 1 };
class One extends mixed {}
class Two extends guarded {}
new mixed("");
new guarded("");
