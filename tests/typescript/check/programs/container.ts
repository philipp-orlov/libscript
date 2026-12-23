// A dependency container: each step adds one service to the type.
type Factory<D, T> = (deps: D) => T;
type Lifetime = "singleton" | "transient";
type Services<R> = { readonly [K in keyof R]: R[K] };

interface Disposable1 {
  dispose(): void | Promise<void>;
}

function isDisposable(x: unknown): x is Disposable1 {
  return typeof x === "object" && x !== null && "dispose" in x && typeof x.dispose === "function";
}

class Container<R extends object = {}> {
  private readonly cache = new Map<PropertyKey, unknown>();

  private constructor(private readonly factories: { [K in keyof R]: { make: Factory<any, R[K]>; life: Lifetime } }) {}

  static empty(): Container {
    return new Container({});
  }

  add<K extends string, T>(
    name: K extends keyof R ? never : K,
    make: Factory<Services<R>, T>,
    life: Lifetime = "singleton",
  ): Container<R & { [P in K]: T }> {
    return new Container({ ...this.factories, [name as string]: { make, life } } as any);
  }

  get<K extends keyof R>(name: K): R[K] {
    if (this.cache.has(name)) return this.cache.get(name) as R[K];
    const { make, life } = this.factories[name];
    const value = make(this.proxy());
    if (life === "singleton") this.cache.set(name, value);
    return value;
  }

  private proxy(): Services<R> {
    return new Proxy({} as Services<R>, { get: (_, key) => this.get(key as keyof R) });
  }

  async dispose(): Promise<number> {
    let count = 0;
    for (const value of this.cache.values()) {
      if (!isDisposable(value)) continue;
      await value.dispose();
      count++;
    }
    this.cache.clear();
    return count;
  }
}

class Logger {
  readonly lines: string[] = [];
  constructor(private readonly prefix: string) {}
  log(message: string): void {
    this.lines.push(`${this.prefix}${message}`);
  }
}

class Database implements Disposable1 {
  constructor(readonly url: string, private readonly logger: Logger) {}
  query<T>(sql: string): Promise<T[]> {
    this.logger.log(sql);
    return Promise.resolve([]);
  }
  async dispose() {
    this.logger.log("closed");
  }
}

class UserService {
  constructor(private readonly deps: { db: Database; logger: Logger }) {}
  async names(): Promise<string[]> {
    const rows = await this.deps.db.query<{ name: string }>("select name from users");
    return rows.map(r => r.name);
  }
}

const container = Container.empty()
  .add("config", () => ({ url: "db://x", debug: true }))
  .add("logger", ({ config }) => new Logger(config.debug ? "[debug] " : ""))
  .add("db", ({ config, logger }) => new Database(config.url, logger))
  .add("users", deps => new UserService(deps))
  .add("now", () => new Date(), "transient");

container
  .get("users")
  .names()
  .then(names => names.map(n => n.toUpperCase()));
const time: number = container.get("now").getTime();
container.dispose().then(n => console.log(n.toFixed(), time));
