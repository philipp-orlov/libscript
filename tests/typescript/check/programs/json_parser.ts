// A JSON tokenizer and parser with exact value types.
type JsonValue = string | number | boolean | null | JsonValue[] | JsonObject;
interface JsonObject {
  [key: string]: JsonValue;
}
type Token =
  | { type: "punct"; value: "{" | "}" | "[" | "]" | ":" | ","; at: number }
  | { type: "string"; value: string; at: number }
  | { type: "number"; value: number; at: number }
  | { type: "word"; value: "true" | "false" | "null"; at: number };
type Punct = Extract<Token, { type: "punct" }>["value"];

class JsonError extends SyntaxError {
  constructor(message: string, readonly at: number) {
    super(`${message} at ${at}`);
  }
}

const words = { true: true, false: false, null: null } as const;
const isPunct = (c: string): c is Punct => "{}[]:,".includes(c);

function* tokenize(text: string): Generator<Token, number> {
  let at = 0;
  while (at < text.length) {
    const c = text[at];
    if (/\s/.test(c)) {
      at++;
    } else if (isPunct(c)) {
      yield { type: "punct", value: c, at: at++ };
    } else if (c === '"') {
      const end = text.indexOf('"', at + 1);
      if (end < 0) throw new JsonError("unterminated string", at);
      yield { type: "string", value: text.slice(at + 1, end), at };
      at = end + 1;
    } else {
      const m = /^(true|false|null)|^-?\d+(\.\d+)?/.exec(text.slice(at));
      if (!m) throw new JsonError(`unexpected ${c}`, at);
      const [word] = m;
      yield word in words
        ? { type: "word", value: word as keyof typeof words, at }
        : { type: "number", value: Number(word), at };
      at += word.length;
    }
  }
  return at;
}

class Parser {
  private readonly tokens: Token[];
  private pos = 0;

  constructor(text: string) {
    this.tokens = [...tokenize(text)];
  }

  private next(): Token {
    const token = this.tokens[this.pos++] as Token | undefined;
    if (!token) throw new JsonError("unexpected end", this.pos);
    return token;
  }

  private accept(value: Punct): boolean {
    const token = this.tokens.at(this.pos);
    if (token?.type !== "punct" || token.value !== value) return false;
    this.pos++;
    return true;
  }

  private expect(value: Punct): void {
    if (!this.accept(value)) throw new JsonError(`expected ${value}`, this.pos);
  }

  value(): JsonValue {
    const token = this.next();
    switch (token.type) {
      case "string":
      case "number":
        return token.value;
      case "word":
        return words[token.value];
      case "punct":
        if (token.value === "[") return this.list("]", () => this.value());
        if (token.value === "{") return Object.fromEntries(this.list("}", () => this.entry()));
        throw new JsonError(`unexpected ${token.value}`, token.at);
    }
  }

  private entry(): [string, JsonValue] {
    const key = this.next();
    if (key.type !== "string") throw new JsonError("expected a key", key.at);
    this.expect(":");
    return [key.value, this.value()];
  }

  private list<T>(close: "]" | "}", item: () => T): T[] {
    const out: T[] = [];
    if (this.accept(close)) return out;
    do out.push(item());
    while (this.accept(","));
    this.expect(close);
    return out;
  }
}

const parsed = new Parser('{ "a": [1, true, null], "b": { "c": "x" } }').value();
if (parsed && typeof parsed === "object" && !Array.isArray(parsed)) {
  const { a, ...rest } = parsed;
  if (Array.isArray(a)) console.log(a.length, a.map(v => typeof v));
  for (const [k, v] of Object.entries(rest)) console.log(k.toUpperCase(), JSON.stringify(v));
}
