// Parser combinators and an expression parser made with them.
type State = { readonly text: string; readonly pos: number };
type Outcome<T> = { ok: true; value: T; next: State } | { ok: false; expected: string; at: number };
type Parsed<P> = P extends Parser<infer T> ? T : never;

class Parser<T> {
  constructor(readonly run: (s: State) => Outcome<T>) {}

  map<U>(f: (value: T) => U): Parser<U> {
    return this.chain(value => succeed(f(value)));
  }

  chain<U>(f: (value: T) => Parser<U>): Parser<U> {
    return new Parser(s => {
      const r = this.run(s);
      return r.ok ? f(r.value).run(r.next) : r;
    });
  }

  or<U>(other: Parser<U>): Parser<T | U> {
    return new Parser<T | U>(s => {
      const r = this.run(s);
      return r.ok ? r : other.run(s);
    });
  }

  many(): Parser<T[]> {
    return new Parser(start => {
      const value: T[] = [];
      let next = start;
      for (;;) {
        const r = this.run(next);
        if (!r.ok || r.next.pos === next.pos) return { ok: true, value, next };
        value.push(r.value);
        next = r.next;
      }
    });
  }

  skip(other: Parser<unknown>): Parser<T> {
    return seq(this, other).map(([value]) => value);
  }

  parse(text: string): T {
    const r = this.run({ text, pos: 0 });
    if (!r.ok) throw new SyntaxError(`expected ${r.expected} at ${r.at}`);
    if (r.next.pos < text.length) throw new SyntaxError(`unexpected "${text[r.next.pos]}"`);
    return r.value;
  }
}

function succeed<T>(value: T): Parser<T> {
  return new Parser(next => ({ ok: true, value, next }));
}

function regex(re: RegExp, expected: string): Parser<string> {
  const sticky = new RegExp(re.source, "y");
  return new Parser(s => {
    sticky.lastIndex = s.pos;
    const m = sticky.exec(s.text);
    return m ? { ok: true, value: m[0], next: { ...s, pos: s.pos + m[0].length } } : { ok: false, expected, at: s.pos };
  });
}

function seq<const P extends readonly Parser<unknown>[]>(...ps: P): Parser<{ -readonly [I in keyof P]: Parsed<P[I]> }> {
  return new Parser(s => {
    const values: unknown[] = [];
    let next = s;
    for (const p of ps) {
      const r = p.run(next);
      if (!r.ok) return r;
      values.push(r.value);
      next = r.next;
    }
    return { ok: true, value: values as { -readonly [I in keyof P]: Parsed<P[I]> }, next };
  });
}

const lazy = <T>(f: () => Parser<T>): Parser<T> => new Parser(s => f().run(s));
const token = <S extends string>(s: S): Parser<S> =>
  regex(new RegExp(`\\s*${s.replace(/[+*()/-]/g, "\\$&")}`), s).map(() => s);

type BinaryOp = "+" | "-" | "*" | "/";
type Expr =
  | { kind: "num"; value: number }
  | { kind: "neg"; arg: Expr }
  | { kind: "bin"; op: BinaryOp; left: Expr; right: Expr };

const num: Parser<Expr> = regex(/\s*\d+(\.\d+)?/, "number").map(t => ({ kind: "num", value: Number(t) }));
const group: Parser<Expr> = seq(token("("), lazy(() => expr), token(")")).map(([, e]) => e);
const neg: Parser<Expr> = seq(token("-"), lazy(() => atom)).map(([, arg]) => ({ kind: "neg", arg }));
const atom: Parser<Expr> = num.or(group).or(neg);

const infix = (operand: Parser<Expr>, op: Parser<BinaryOp>): Parser<Expr> =>
  seq(operand, seq(op, operand).many()).map(([first, rest]) =>
    rest.reduce<Expr>((left, [op, right]) => ({ kind: "bin", op, left, right }), first),
  );

const product = infix(atom, token("*").or(token("/")));
const expr: Parser<Expr> = infix(product, token("+").or(token("-")));

function evaluate(e: Expr): number {
  switch (e.kind) {
    case "num":
      return e.value;
    case "neg":
      return -evaluate(e.arg);
    case "bin": {
      const [l, r] = [evaluate(e.left), evaluate(e.right)];
      return e.op === "+" ? l + r : e.op === "-" ? l - r : e.op === "*" ? l * r : l / r;
    }
  }
}

console.log(evaluate(expr.parse("1 + 2 * (3 - -4)")).toFixed(2));
