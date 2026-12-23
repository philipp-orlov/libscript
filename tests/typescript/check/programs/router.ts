// A router with parameters taken from the path pattern.
type Method = "GET" | "POST" | "DELETE";
type Split<S extends string> = S extends `${infer H}/${infer R}` ? H | Split<R> : S;
type ParamName<S extends string> = S extends `:${infer N}?` ? { name: N; optional: true } : S extends `:${infer N}` ? { name: N; optional: false } : never;
type Names<P extends string, O extends boolean> = Extract<ParamName<Split<P>>, { optional: O }>["name"];
type Params<P extends string> = { [K in Names<P, false>]: string } & { [K in Names<P, true>]?: string };

interface Request<P extends string> {
  readonly method: Method;
  readonly path: string;
  readonly params: Params<P>;
  readonly query: ReadonlyMap<string, string>;
}

type Reply = { status: number; body?: unknown } | string;
type Handler<P extends string> = (req: Request<P>) => Reply | Promise<Reply>;

interface Route {
  method: Method;
  pattern: RegExp;
  names: string[];
  handler: Handler<any>;
}

class Router<Prefix extends string = ""> {
  private readonly routes: Route[] = [];

  constructor(private readonly prefix: Prefix) {}

  private add<P extends string>(method: Method, path: P, handler: Handler<P>): this {
    const names: string[] = [];
    const source = path.replace(/\/:(\w+)(\??)/g, (_, name: string, opt: string) => {
      names.push(name);
      return opt ? "(?:/([^/]+))?" : "/([^/]+)";
    });
    this.routes.push({ method, pattern: new RegExp(`^${this.prefix}${source}$`), names, handler });
    return this;
  }

  get<P extends `/${string}`>(path: P, handler: Handler<P>) {
    return this.add("GET", path, handler);
  }

  post<P extends `/${string}`>(path: P, handler: Handler<P>) {
    return this.add("POST", path, handler);
  }

  delete<P extends `/${string}`>(path: P, handler: Handler<P>) {
    return this.add("DELETE", path, handler);
  }

  async handle(method: Method, url: string): Promise<{ status: number; body: string }> {
    const [path = "/", search = ""] = url.split("?");
    const query = new Map(search.split("&").map(p => p.split("=", 2) as [string, string]));
    for (const route of this.routes) {
      const match = route.method === method && route.pattern.exec(path);
      if (!match) continue;
      const params = Object.fromEntries(route.names.map((n, i) => [n, match[i + 1]]));
      const reply = await route.handler({ method, path, params, query });
      return typeof reply === "string" ? { status: 200, body: reply } : { status: reply.status, body: JSON.stringify(reply.body) ?? "" };
    }
    return { status: 404, body: "not found" };
  }
}

const users = new Map<number, { id: number; name: string }>();

const app = new Router("/api")
  .get("/users/:id", ({ params }) => {
    const user = users.get(Number(params.id));
    return user ? { status: 200, body: user } : { status: 404 };
  })
  .get("/files/:dir/:file?", req => req.params.dir + (req.params.file?.toUpperCase() ?? ""))
  .post("/users", async req => {
    const id = users.size + 1;
    users.set(id, { id, name: req.query.get("name") ?? "nobody" });
    return { status: 201, body: id };
  })
  .delete("/users/:id", ({ params: { id } }) => ({ status: users.delete(+id) ? 204 : 404 }));

app.handle("GET", "/api/users/1").then(r => console.log(r.status.toFixed(), r.body.length));

export type { Params, Router };
