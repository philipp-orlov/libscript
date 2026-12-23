// Plugins with hooks. The types of the hooks decide how the host runs them.
interface HookMap {
  config(config: Config): Config | void;
  resolve(id: string, from: string | null): string | null | Promise<string | null>;
  transform(code: string, id: string): string | { code: string; map?: string } | null;
  done(stats: Readonly<Stats>): void | Promise<void>;
}
interface Config {
  root: string;
  define: Record<string, string>;
  minify?: boolean;
}
interface Stats {
  files: number;
  warnings: string[];
}

type HookName = keyof HookMap;
type Ordered<F> = F | { order: "pre" | "post"; handler: F };
interface PluginContext {
  readonly name: string;
  warn(message: string): void;
}
type Bound<F> = F extends (...args: infer A) => infer R ? (this: PluginContext, ...args: A) => R : never;
type HostPlugin = { name: string; apply?: "build" | "serve" } & { [K in HookName]?: Ordered<Bound<HookMap[K]>> };
type PluginOption = HostPlugin | false | null | undefined | PluginOption[];

function flatten(options: PluginOption[]): HostPlugin[] {
  return options.flatMap(o => (Array.isArray(o) ? flatten(o) : o ? [o] : []));
}

const rank = { pre: 0, normal: 1, post: 2 } as const satisfies Record<string, number>;

class Host {
  private readonly plugins: readonly HostPlugin[];
  private readonly stats: Stats = { files: 0, warnings: [] };

  constructor(options: PluginOption[], private readonly mode: NonNullable<HostPlugin["apply"]>) {
    this.plugins = flatten(options).filter(p => p.apply === undefined || p.apply === this.mode);
  }

  private *hooks<K extends HookName>(name: K): Generator<{ plugin: HostPlugin; handler: HookMap[K] }> {
    const found = this.plugins.flatMap(plugin => {
      const hook = plugin[name];
      if (!hook) return [];
      const [order, handler] = typeof hook === "function" ? (["normal", hook] as const) : ([hook.order, hook.handler] as const);
      const context: PluginContext = { name: plugin.name, warn: m => void this.stats.warnings.push(`${plugin.name}: ${m}`) };
      return [{ plugin, order, handler: (handler as Function).bind(context) as HookMap[K] }];
    });
    yield* found.sort((a, b) => rank[a.order] - rank[b.order]);
  }

  configure(initial: Config): Config {
    let config = initial;
    for (const { handler } of this.hooks("config")) config = handler(config) ?? config;
    return config;
  }

  async resolve(id: string, from: string | null = null): Promise<string> {
    for (const { handler } of this.hooks("resolve")) {
      const found = await handler(id, from);
      if (found !== null) return found;
    }
    throw new Error(`cannot resolve ${id}${from ? ` from ${from}` : ""}`);
  }

  transform(code: string, id: string): string {
    this.stats.files++;
    for (const { handler } of this.hooks("transform")) {
      const result = handler(code, id);
      if (result === null) continue;
      code = typeof result === "string" ? result : result.code;
    }
    return code;
  }

  async finish(): Promise<Stats> {
    await Promise.all([...this.hooks("done")].map(({ handler }) => handler(this.stats)));
    return { ...this.stats };
  }
}

const define = (values: Record<string, string>): HostPlugin => ({
  name: "define",
  config: config => ({ ...config, define: { ...config.define, ...values } }),
  transform(code) {
    if (code.length === 0) this.warn("empty file");
    return Object.entries(values).reduce((text, [k, v]) => text.replaceAll(k, v), code);
  },
});
const aliases: HostPlugin = {
  name: "aliases",
  resolve: { order: "pre", handler: id => (id.startsWith("@/") ? id.replace("@", "/src") : null) },
  transform: (code, id) => (id.endsWith(".css") ? { code: `export default ${JSON.stringify(code)}` } : null),
};
const report: HostPlugin = {
  name: "report",
  apply: "build",
  async done(stats) {
    console.log(stats.files.toFixed(), stats.warnings.map(w => w.length));
  },
};

const host = new Host([define({ DEBUG: "false" }), [aliases, [report]], Math.random() > 2 && report], "build");
const config = host.configure({ root: "/", define: {} });
console.log(config.define.DEBUG, config.minify ?? false);
host.resolve("@/a").then(file => console.log(host.transform("DEBUG", file)));
host.finish().then(({ warnings: [first] }) => console.log(first.length));
