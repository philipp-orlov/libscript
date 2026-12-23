// A pool which runs tasks with a limit, retries and progress.
type Task<T> = (signal: AbortSignal) => Promise<T>;
type Settled<T> = { status: "done"; value: T; tries: number } | { status: "failed"; reason: unknown; tries: number } | { status: "canceled" };

interface PoolOptions {
  limit: number;
  retries?: number;
  delay?: (attempt: number) => number;
  onProgress?: (done: number, total: number) => void;
}

class PoolError extends Error {
  override readonly name = "PoolError";
  constructor(readonly errors: readonly unknown[]) {
    super(`${errors.length} task(s) failed`);
  }
}

const sleep = (ms: number) => new Promise<void>(resolve => setTimeout(resolve, ms));

class Pool {
  readonly #options: Required<PoolOptions>;
  readonly #abort = new AbortController();
  #active = 0;
  #waiting: (() => void)[] = [];

  constructor({ limit, retries = 0, delay = n => 2 ** n, onProgress = () => {} }: PoolOptions) {
    if (!Number.isInteger(limit) || limit < 1) throw new RangeError("limit");
    this.#options = { limit, retries, delay, onProgress };
  }

  cancel(reason?: unknown): void {
    this.#abort.abort(reason);
    for (const wake of this.#waiting.splice(0)) wake();
  }

  async #acquire(): Promise<Disposable1> {
    while (this.#active >= this.#options.limit) {
      await new Promise<void>(resolve => this.#waiting.push(resolve));
    }
    this.#active++;
    return {
      release: () => {
        this.#active--;
        this.#waiting.shift()?.();
      },
    };
  }

  async #attempt<T>(task: Task<T>): Promise<Settled<T>> {
    const { retries, delay } = this.#options;
    for (let tries = 1; ; tries++) {
      if (this.#abort.signal.aborted) return { status: "canceled" };
      try {
        return { status: "done", value: await task(this.#abort.signal), tries };
      } catch (reason) {
        if (tries > retries) return { status: "failed", reason, tries };
        await sleep(delay(tries));
      }
    }
  }

  async settle<const T extends readonly Task<unknown>[]>(tasks: T): Promise<{ -readonly [K in keyof T]: Settled<Awaited<ReturnType<T[K]>>> }> {
    let done = 0;
    const results = tasks.map(async task => {
      const slot = await this.#acquire();
      try {
        return await this.#attempt(task);
      } finally {
        slot.release();
        this.#options.onProgress(++done, tasks.length);
      }
    });
    return (await Promise.all(results)) as { -readonly [K in keyof T]: Settled<Awaited<ReturnType<T[K]>>> };
  }

  async all<T>(tasks: Iterable<Task<T>>): Promise<T[]> {
    const settled = (await this.settle([...tasks])) as Settled<T>[];
    const errors = settled.flatMap(s => (s.status === "failed" ? [s.reason] : []));
    if (errors.length > 0) throw new PoolError(errors);
    return settled.filter((s): s is Extract<Settled<T>, { status: "done" }> => s.status === "done").map(s => s.value);
  }
}

interface Disposable1 {
  release(): void;
}

async function main(): Promise<void> {
  const pool = new Pool({ limit: 2, retries: 1, onProgress: (done, total) => console.log(`${done}/${total}`) });
  const [a, b] = await pool.settle([async () => 1, async signal => (signal.aborted ? "late" : "early")]);
  if (a.status === "done") console.log(a.value.toFixed(), a.tries);
  if (b.status === "done") console.log(b.value.toUpperCase());
  const lengths = await pool.all(["a", "bb"].map(s => async () => s.length));
  const sum: number = lengths.reduce((x, y) => x + y, 0);
  try {
    await pool.all([() => Promise.reject(new Error("no"))]);
  } catch (e) {
    if (e instanceof PoolError) console.log(e.errors.length + sum);
    else throw e;
  }
}

main().finally(() => console.log("end"));
