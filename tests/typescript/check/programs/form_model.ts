// A typed form: values, rules, errors and paths.
type Primitive = string | number | boolean | Date | null | undefined;
type Path<T> = T extends Primitive
  ? never
  : T extends readonly (infer E)[]
    ? `${number}` | `${number}.${Path<E>}`
    : { [K in keyof T & string]: K | `${K}.${Path<T[K]>}` }[keyof T & string];
type At<T, P extends string> = P extends `${infer Head}.${infer Tail}`
  ? At<Child<T, Head>, Tail>
  : Child<T, P>;
type Child<T, K extends string> = T extends readonly (infer E)[]
  ? E
  : K extends keyof T
    ? T[K]
    : never;

type Rule<V> = (value: V) => string | undefined;
type Rules<T> = { [P in Path<T>]?: Rule<At<T, P>> | Rule<At<T, P>>[] };
type FormErrors<T> = Partial<Record<Path<T>, string[]>>;

interface FormState<T> {
  readonly values: T;
  readonly errors: FormErrors<T>;
  readonly touched: ReadonlySet<Path<T>>;
}
type Listener<T> = (state: FormState<T>) => void;

const required: Rule<string> = v => (v.trim() === "" ? "required" : undefined);
const min = (n: number): Rule<number> => v => (v < n ? `at least ${n}` : undefined);
const matches = (re: RegExp): Rule<string> => v => (re.test(v) ? undefined : `must match ${re.source}`);

function read(root: unknown, path: string): unknown {
  return path.split(".").reduce<unknown>((node, key) => {
    if (typeof node !== "object" || node === null) return undefined;
    return (node as Record<string, unknown>)[key];
  }, root);
}

function write(root: unknown, [head, ...tail]: string[], value: unknown): unknown {
  if (head === undefined) return value;
  if (Array.isArray(root)) return root.map((x, i) => (i === Number(head) ? write(x, tail, value) : x));
  const object = (root ?? {}) as Record<string, unknown>;
  return { ...object, [head]: write(object[head], tail, value) };
}

class Form<T extends object> {
  #state: FormState<T>;
  readonly #listeners = new Set<Listener<T>>();

  constructor(initial: T, private readonly rules: Rules<T>) {
    this.#state = { values: initial, errors: {}, touched: new Set() };
  }

  get<P extends Path<T>>(path: P): At<T, P> {
    return read(this.#state.values, path) as At<T, P>;
  }

  set<P extends Path<T>>(path: P, value: At<T, P>): this {
    const values = write(this.#state.values, path.split("."), value) as T;
    const touched = new Set([...this.#state.touched, path]);
    this.#state = { ...this.#state, values, touched };
    for (const listener of this.#listeners) listener(this.#state);
    return this;
  }

  subscribe(listener: Listener<T>): () => boolean {
    this.#listeners.add(listener);
    return () => this.#listeners.delete(listener);
  }

  validate(): FormErrors<T> {
    const errors: Record<string, string[]> = {};
    for (const [path, rule] of Object.entries(this.rules) as [string, Rule<unknown> | Rule<unknown>[]][]) {
      const found = [rule]
        .flat()
        .map(r => r(this.get(path as Path<T>)))
        .filter(m => m !== undefined);
      if (found.length > 0) errors[path] = found;
    }
    return errors as FormErrors<T>;
  }
}

interface Order {
  customer: { name: string; email: string };
  lines: { sku: string; count: number }[];
  gift: boolean;
}

const form = new Form<Order>(
  { customer: { name: "", email: "a@b" }, lines: [{ sku: "x", count: 0 }], gift: false },
  {
    "customer.name": required,
    "customer.email": [required, matches(/@/)],
    "lines.0.count": min(1),
  },
);
const stop1 = form.subscribe(({ values, touched }) => console.log(values.customer.name.length, touched.size));
form.set("customer.name", "Ann").set("lines.0.count", 2).set("gift", true);
const count: number = form.get("lines.0.count");
const firstName = form.get("customer.name").toUpperCase();
console.log(count + 1, firstName, stop1());
for (const [path, messages] of Object.entries(form.validate())) console.log(path, messages);
