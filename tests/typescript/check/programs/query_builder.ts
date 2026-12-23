// A query builder which knows the tables and the selected columns.
interface Tables {
  users: { id: number; name: string; email: string | null; created: Date };
  posts: { id: number; author: number; title: string; draft: boolean };
}
type TableName = keyof Tables;
type Column<T extends TableName> = keyof Tables[T] & string;
type Qualified<T extends TableName> = { [K in T]: `${K}.${Column<K>}` }[T];
type ColumnType<T extends TableName, C> = C extends `${infer N}.${infer K}`
  ? N extends T
    ? K extends keyof Tables[N]
      ? Tables[N][K]
      : never
    : never
  : never;
type Op<V> = V extends number | Date ? "=" | "<" | ">" : V extends string ? "=" | "like" : "=";
type Row<T extends TableName, C extends string> = { [K in C as K extends `${string}.${infer N}` ? N : K]: ColumnType<T, K> };

interface Clause {
  column: string;
  op: string;
  value: unknown;
}

class Query<T extends TableName, C extends string = never> {
  private constructor(
    private readonly tables: readonly TableName[],
    private readonly columns: readonly string[],
    private readonly clauses: readonly Clause[],
    private readonly max?: number,
  ) {}

  static from<T extends TableName>(table: T): Query<T> {
    return new Query([table], [], []);
  }

  join<U extends Exclude<TableName, T>>(table: U, left: Qualified<T>, right: Qualified<U>): Query<T | U, C> {
    return new Query([...this.tables, table], this.columns, [...this.clauses, { column: left, op: "=", value: right }], this.max);
  }

  select<const N extends readonly Qualified<T>[]>(...columns: N): Query<T, C | N[number]> {
    return new Query(this.tables, [...this.columns, ...columns], this.clauses, this.max);
  }

  where<K extends Qualified<T>>(column: K, op: Op<ColumnType<T, K>>, value: ColumnType<T, K>): this {
    return new Query(this.tables, this.columns, [...this.clauses, { column, op, value }], this.max) as this;
  }

  limit(max: number): Query<T, C> {
    return new Query(this.tables, this.columns, this.clauses, max);
  }

  toSql(): [sql: string, params: unknown[]] {
    const where = this.clauses.map((c, i) => `${c.column} ${c.op} $${i + 1}`).join(" and ");
    const sql = `select ${this.columns.join(", ") || "*"} from ${this.tables.join(", ")}${where && ` where ${where}`}`;
    return [this.max === undefined ? sql : `${sql} limit ${this.max}`, this.clauses.map(c => c.value)];
  }

  async run(db: { query(sql: string, params: unknown[]): Promise<unknown[]> }): Promise<Row<T, C>[]> {
    return (await db.query(...this.toSql())) as Row<T, C>[];
  }
}

const db = { query: async (sql: string, params: unknown[]) => [{ sql, params }] };

async function main() {
  const rows = await Query.from("users")
    .select("users.name", "users.email")
    .where("users.id", ">", 10)
    .where("users.name", "like", "a%")
    .limit(5)
    .run(db);
  for (const { name, email } of rows) {
    console.log(name.toUpperCase(), email?.length ?? 0);
  }
  const joined = await Query.from("posts")
    .join("users", "posts.author", "users.id")
    .select("posts.title", "users.created")
    .where("posts.draft", "=", false)
    .run(db);
  const first = joined[0];
  const title: string = first.title;
  const time: number = first.created.getTime();
  return { title, time };
}

main().then(r => console.log(r.title.length + r.time));
