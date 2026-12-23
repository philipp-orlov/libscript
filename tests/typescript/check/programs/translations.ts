// Messages with parameters which the types read from the text.
type ParamsOf<S extends string> = S extends `${string}{${infer P}}${infer Rest}` ? P | ParamsOf<Rest> : never;
type ArgKind = { number: number; date: Date; text: string };
type ParseArg<P extends string> = P extends `${infer Name}:${infer Kind extends keyof ArgKind}` ? { name: Name; type: ArgKind[Kind] } : { name: P; type: string };
type ArgsOf<S extends string> = { [A in ParseArg<ParamsOf<S>> as A["name"]]: A["type"] };
type Flatten<T, Prefix extends string = ""> = {
  [K in keyof T & string]: T[K] extends string ? { key: `${Prefix}${K}`; text: T[K] } : Flatten<T[K], `${Prefix}${K}.`>;
}[keyof T & string];
type Catalog<T> = { [E in Flatten<T> as E extends { key: infer K extends string } ? K : never]: E extends { text: infer X extends string } ? X : never };
type SameShape<T> = { [K in keyof T]: T[K] extends string ? string : SameShape<T[K]> };

const en = {
  title: "Welcome",
  cart: {
    empty: "Your cart is empty",
    items: "{count:number} items for {user}",
    ship: { on: "Ships on {day:date}" },
  },
} as const;
type Messages = Catalog<typeof en>;
type Key = keyof Messages;

const de: SameShape<typeof en> = {
  title: "Willkommen",
  cart: {
    empty: "Dein Wagen ist leer",
    items: "{count:number} Artikel von {user}",
    ship: { on: "Versand am {day:date}" },
  },
};

const locales = { en, de } satisfies Record<string, SameShape<typeof en>>;
type Locale = keyof typeof locales;

function lookup(tree: unknown, path: string): string | undefined {
  let node = tree;
  for (const part of path.split(".")) {
    if (typeof node !== "object" || node === null || !(part in node)) return undefined;
    node = (node as Record<string, unknown>)[part];
  }
  return typeof node === "string" ? node : undefined;
}

function translator(locale: Locale) {
  const format = (value: unknown): string =>
    value instanceof Date ? value.toLocaleDateString(locale) : typeof value === "number" ? value.toLocaleString(locale) : String(value);

  return function t<K extends Key>(key: K, ...[args]: {} extends ArgsOf<Messages[K]> ? [] : [args: ArgsOf<Messages[K]>]): string {
    const text = lookup(locales[locale], key) ?? key;
    return text.replace(/\{(\w+)(?::\w+)?\}/g, (_, name: string) => format((args as Record<string, unknown> | undefined)?.[name]));
  };
}

const t = translator("de");
console.log(t("title"), t("cart.empty"));
console.log(t("cart.items", { count: 3, user: "Ann" }).length);
console.log(t("cart.ship.on", { day: new Date(0) }));
const keys: Key[] = ["title", "cart.empty", "cart.items", "cart.ship.on"];
console.log(keys.map(k => k.split(".").length));
