// Event sourcing: the balance is computed from a list of events.
declare const brand: unique symbol;
type Brand<T, B extends string> = T & { readonly [brand]: B };
type AccountId = Brand<string, "AccountId">;
type Cents = Brand<number, "Cents">;

const accountId = (s: string): AccountId => s as AccountId;
const cents = (n: number): Cents => {
  if (!Number.isInteger(n)) throw new RangeError("not an integer");
  return n as Cents;
};
const add = (a: Cents, b: Cents): Cents => cents(a + b);

interface Events {
  opened: { owner: string };
  deposited: { amount: Cents };
  withdrawn: { amount: Cents; note?: string };
  closed: {};
}
type EventOf<K extends keyof Events = keyof Events> = {
  [P in K]: { readonly kind: P; readonly account: AccountId; readonly at: Date } & Readonly<Events[P]>;
}[K];

type Account =
  | { status: "none" }
  | { status: "open"; owner: string; balance: Cents }
  | { status: "closed"; owner: string };

type Appliers = { [K in keyof Events]: (state: Account, event: EventOf<K>) => Account };

const appliers: Appliers = {
  opened: (_, e) => ({ status: "open", owner: e.owner, balance: cents(0) }),
  deposited: (s, e) => (s.status === "open" ? { ...s, balance: add(s.balance, e.amount) } : s),
  withdrawn: (s, e) => (s.status === "open" ? { ...s, balance: cents(s.balance - e.amount) } : s),
  closed: s => (s.status === "open" ? { status: "closed", owner: s.owner } : s),
};

function apply<K extends keyof Events>(state: Account, event: EventOf<K>): Account {
  const f = appliers[event.kind] as (s: Account, e: EventOf<K>) => Account;
  return f(state, event);
}

type Outcome<T, E extends string> = { ok: true; value: T } | { ok: false; error: E };

class Ledger {
  readonly #events: EventOf[] = [];

  #append<K extends keyof Events>(kind: K, account: AccountId, data: Events[K]): void {
    this.#events.push({ kind, account, at: new Date(0), ...data } as unknown as EventOf);
  }

  state(id: AccountId): Account {
    return this.#events.filter(e => e.account === id).reduce<Account>((s, e) => apply(s, e), { status: "none" });
  }

  open(id: AccountId, owner: string): Outcome<AccountId, "exists"> {
    if (this.state(id).status !== "none") return { ok: false, error: "exists" };
    this.#append("opened", id, { owner });
    return { ok: true, value: id };
  }

  withdraw(id: AccountId, amount: Cents, note?: string): Outcome<Cents, "not-open" | "too-little"> {
    const state = this.state(id);
    if (state.status !== "open") return { ok: false, error: "not-open" };
    if (state.balance < amount) return { ok: false, error: "too-little" };
    this.#append("withdrawn", id, note === undefined ? { amount } : { amount, note });
    return { ok: true, value: cents(state.balance - amount) };
  }

  deposit(id: AccountId, amount: Cents): void {
    this.#append("deposited", id, { amount });
  }

  *history(id: AccountId): Iterable<string> {
    for (const e of this.#events) {
      if (e.account !== id) continue;
      switch (e.kind) {
        case "opened":
          yield `opened by ${e.owner}`;
          break;
        case "deposited":
        case "withdrawn":
          yield `${e.kind} ${e.amount.toFixed(2)}`;
          break;
        case "closed":
          yield "closed";
      }
    }
  }
}

const ledger = new Ledger();
const id = accountId("a-1");
ledger.open(id, "Ann");
ledger.deposit(id, cents(500));
const result = ledger.withdraw(id, cents(200), "rent");
if (result.ok) console.log(result.value + 1);
else console.log(result.error === "not-open" ? "open it first" : "too little");
console.log([...ledger.history(id)].map(l => l.length));
