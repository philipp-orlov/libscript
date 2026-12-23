// Models with columns, relations and typed filters.
interface ColumnDef<T, Null extends boolean = boolean, Default extends boolean = boolean> {
  readonly kind: "column";
  readonly sql: string;
  readonly nullable: Null;
  readonly hasDefault: Default;
  readonly decode: (raw: unknown) => T;
}
interface Relation<M extends string> {
  readonly kind: "many" | "one";
  readonly model: M;
}
type Field = ColumnDef<any> | Relation<string>;
type Fields = Record<string, Field>;
type Schema = Record<string, Fields>;

type ColumnValue<F> = F extends ColumnDef<infer T, infer N, any> ? (true extends N ? T | null : T) : never;
type ColumnKeys<F extends Fields> = { [K in keyof F]: F[K] extends ColumnDef<any> ? K : never }[keyof F];
type RelationKeys<F extends Fields> = Exclude<keyof F, ColumnKeys<F>>;
type AutoKeys<F extends Fields> = {
  [K in ColumnKeys<F>]: F[K] extends ColumnDef<any, true> | ColumnDef<any, any, true> ? K : never;
}[ColumnKeys<F>];

type Entity<F extends Fields> = { [K in ColumnKeys<F>]: ColumnValue<F[K]> };
type Insert<F extends Fields> = { [K in Exclude<ColumnKeys<F>, AutoKeys<F>>]: ColumnValue<F[K]> } & { [K in AutoKeys<F>]?: ColumnValue<F[K]> };
type Filter<V> = V | { in: readonly V[] } | (V extends number | Date ? { gt?: V; lt?: V } : V extends string ? { like: string } : never);
type Where<F extends Fields> = { [K in ColumnKeys<F>]?: Filter<ColumnValue<F[K]>> };
type Related<S extends Schema, R> = R extends { kind: infer K; model: infer M extends keyof S }
  ? K extends "many" ? Entity<S[M]>[] : Entity<S[M]> | null
  : never;

const column = <T>(sql: string, decode: (raw: unknown) => T): ColumnDef<T, false, false> => ({ kind: "column", sql, nullable: false, hasDefault: false, decode });
const int = () => column("integer", Number);
const text = <T extends string = string>() => column("text", raw => String(raw) as T);
const date = () => column("timestamp", raw => new Date(String(raw)));
const nullable = <T, D extends boolean>(c: ColumnDef<T, false, D>): ColumnDef<T, true, D> => ({ ...c, nullable: true });
const auto = <T, N extends boolean>(c: ColumnDef<T, N, false>): ColumnDef<T, N, true> => ({ ...c, hasDefault: true });
const many = <const M extends string>(model: M) => ({ kind: "many", model }) as const satisfies Relation<M>;
const one = <const M extends string>(model: M) => ({ kind: "one", model }) as const satisfies Relation<M>;

const schema = {
  user: { id: auto(int()), email: text(), bio: nullable(text()), role: text<"admin" | "member">(), posts: many("post") },
  post: { id: auto(int()), title: text(), at: auto(date()), authorId: int(), author: one("user") },
};

class Repository<S extends Schema, M extends keyof S> {
  private rows: Entity<S[M]>[] = [];
  constructor(private readonly schema: S, readonly model: M) {}

  async insert(row: Insert<S[M]>): Promise<Entity<S[M]>> {
    const entity = { ...row } as unknown as Entity<S[M]>;
    this.rows.push(entity);
    return entity;
  }

  async find(where: Where<S[M]>): Promise<Entity<S[M]>[]> {
    const keys = Object.keys(where) as ColumnKeys<S[M]>[];
    return this.rows.filter(r => keys.every(k => matches(r[k], where[k])));
  }

  async load<K extends RelationKeys<S[M]>>(entity: Entity<S[M]>, relation: K): Promise<Related<S, S[M][K]>> {
    const def: Field = this.schema[this.model][relation];
    return (def.kind === "many" ? [] : null) as Related<S, S[M][K]>;
  }
}

function matches(value: unknown, filter: unknown): boolean {
  if (typeof filter !== "object" || filter === null) return value === filter;
  if ("in" in filter && Array.isArray(filter.in)) return filter.in.includes(value);
  if ("like" in filter && typeof value === "string") return value.includes(String(filter.like));
  return typeof value === "number" && (!("gt" in filter) || value > Number(filter.gt));
}

async function demo() {
  const users = new Repository(schema, "user");
  const posts = new Repository(schema, "post");
  const u = await users.insert({ email: "a@b.c", role: "admin" });
  const bio: string = u.bio?.trim() ?? "";
  await posts.insert({ title: "x", authorId: u.id, at: new Date(0) });
  const recent = await posts.find({ at: { gt: new Date(1) }, title: { like: "x" }, id: { in: [1, 2] } });
  const titles: string[] = recent.map(p => p.title.toLowerCase());
  const mine = await users.load(u, "posts");
  const author = await posts.load(recent[0], "author");
  return { bio, titles, count: mine.map(p => p.at.getTime()).length, role: author?.role };
}

demo().then(d => console.log(d.count + d.titles.length));
