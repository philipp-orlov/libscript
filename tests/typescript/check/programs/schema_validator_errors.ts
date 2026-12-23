// A validator library with inference of the static type.
type Result<T> = { ok: true; value: T } | { ok: false; issues: Issue[] };
interface Issue {
  path: (string | number)[];
  message: string;
}

abstract class Schema<T> {
  declare readonly _type: T;
  abstract parseAt(input: unknown, path: Issue["path"]): Result<T>;

  parse(input: unknown): T {
    const r = this.parseAt(input, []);
    if (r.ok) return r.issues;
    throw new TypeError(r.issues.map(i => `${i.path.join(".")}: ${i.message}`).join("\n"));
  }
  optional(): Schema<T | undefined> {
    return new Optional(this);
  }
  refine(check: (value: T) => boolean, message: string): Schema<T> {
    return new Refined(this, check, message);
  }
  transform<U>(f: (value: T) => U): Schema<U> {
    return new Transformed(this, f);
  }
}

type Infer<S extends Schema<any>> = S["_type"];

const fail = (path: Issue["path"], message: string): { ok: false; issues: Issue[] } => ({ ok: false, issues: [{ path, message }] });

class Prim<T> extends Schema<T> {
  constructor(private readonly name: string, private readonly test: (x: unknown) => x is T) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<T> {
    return this.test(input) ? { ok: true, value: input } : fail(path, `expected ${this.name}`);
  }
}

class Optional<T> extends Schema<T | undefined> {
  constructor(private readonly inner: Schema<T>) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<T | undefined> {
    return input === undefined ? { ok: true, value: undefined } : this.inner.parseAt(input);
  }
}

class Refined<T> extends Schema<T> {
  constructor(private inner: Schema<T>, private check: (v: T) => boolean, private message: string) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<T> {
    const r = this.inner.parseAt(input, path);
    return r.ok && !this.check(r.value) ? fail(path, this.message) : r;
  }
}

class Transformed<T, U> extends Schema<U> {
  constructor(private inner: Schema<T>, private f: (v: T) => U) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<U> {
    const r = this.inner.parseAt(input, path);
    return r.ok ? { ok: true, value: this.f(r.value) } : r;
  }
}

class Arr<T> extends Schema<T[]> {
  constructor(private readonly item: Schema<T>) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<T[]> {
    if (!Array.isArray(input)) return fail(path, "expected array");
    const value: T[] = [];
    const issues: Issue[] = [];
    input.forEach((x, i) => {
      const r = this.item.parseAt(x, [...path, i]);
      if (r.ok) value.push(r.value);
      else issues.push(...r.issues);
    });
    return issues.length ? { ok: false, issues } : { ok: true, value };
  }
}

type Shape = Record<string, Schema<any>>;
type OptionalKeys<S extends Shape> = { [K in keyof S]: undefined extends Infer<S[K]> ? K : never }[keyof S];
type Simplify<T> = { [K in keyof T]: T[K] } & {};
type InferShape<S extends Shape> = Simplify<
  { [K in Exclude<keyof S, OptionalKeys<S>>]: Infer<S[K]> } & { [K in OptionalKeys<S>]?: Infer<S[K]> }
>;

class Obj<S extends Shape> extends Schema<InferShape<S>> {
  constructor(readonly shape: S) {
    super();
  }
  parseAt(input: unknown, path: Issue["path"]): Result<InferShape<S>> {
    if (typeof input !== "object" || input === null) return fail(path, "expected object");
    const out: Record<string, unknown> = {};
    const issues: Issue[] = [];
    for (const key in this.shape) {
      const r = this.shape[key].parseAt((input as Record<string, unknown>)[key], [...path, key]);
      if (r.ok) out[key] = r.value;
      else issues.push(...r.issues);
    }
    return issues.length ? { ok: false, issues } : { ok: true, value: out as InferShape<S> };
  }
  extend<E extends Shape>(more: E): Obj<S & E> {
    return new Obj({ ...this.shape, ...more });
  }
}

const z = {
  string: () => new Prim("string", (x): x is string => typeof x === "string"),
  number: () => new Prim("number", (x): x is number => typeof x === "number"),
  boolean: () => new Prim("boolean", (x): x is boolean => typeof x === "boolean"),
  literal: <const L extends string | number>(l: L) => new Prim(`${l}`, (x): x is L => x === l),
  array: <T>(s: Schema<T>) => new Arr(s),
  object: <S extends Shape>(shape: S) => new Obj(shape),
};

const User = z.object({
  id: z.number().refine(n => n.length > 0, "must be positive"),
  name: z.string(),
  role: z.literal("admin"),
  tags: z.array("string"),
  nick: z.string().optional(),
  born: z.string().transform(s => new Date(s)),
});
type User = Infer<typeof User>;

const user: User = { id: 1, name: "a", role: "user", tags: [1], born: "now" };
const parsed = User.parse(JSON.parse("{}"));
const year: string = parsed.born.getFullYear(); parsed.age;
const nick: string | undefined = parsed.nick.toUpperCase();
const Admin = User.extend({ level: z.number() });
const level: number = Admin.parse({}).levl;
console.log(user, year, nick, level);
