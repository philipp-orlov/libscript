// A generic graph with search algorithms and a priority queue.
type Compare<T> = (a: T, b: T) => number;

class Heap<T> implements Iterable<T> {
  private readonly items: T[] = [];
  constructor(private readonly compare: Compare<T>, init: Iterable<T> = []) {
    for (const x of init) this.push(x);
  }

  get size(): number {
    return this.items.length;
  }

  push(value: T): this {
    let i = this.items.push(value) - 1;
    while (i > 0) {
      const parent = (i - 1) >> 1;
      if (this.compare(this.items[i], this.items[parent]) >= 0) break;
      this.swap(i, parent);
      i = parent;
    }
    return this;
  }

  pop(): T | undefined {
    const top = this.items[0];
    const last = this.items.pop();
    if (last === undefined || this.items.length === 0) return last;
    this.items[0] = last;
    for (let i = 0; ; ) {
      const kids = [2 * i + 1, 2 * i + 2].filter(k => k < this.items.length);
      const best = kids.reduce((a, b) => (this.compare(this.items[a], this.items[b]) <= 0 ? a : b), i);
      if (best === i) return top;
      this.swap(i, best);
      i = best;
    }
  }

  private swap(i: number, j: number): void {
    [this.items[i], this.items[j]] = [this.items[j], this.items[i]];
  }

  *[Symbol.iterator](): Iterator<T> {
    yield* this.items;
  }
}

interface Edge<N, W = number> {
  from: N;
  to: N;
  weight: W;
}

class Graph<N extends string> {
  readonly #edges: Map<N, Edge<N>[]> = new Map();

  static of<const E extends readonly (readonly [string, string, number])[]>(edges: E): Graph<E[number][0] | E[number][1]> {
    const g = new Graph<E[number][0] | E[number][1]>();
    for (const [from, to, weight] of edges) g.connect(from, to, weight);
    return g;
  }

  connect(from: N, to: N, weight = 1): this {
    for (const n of [from, to]) if (!this.#edges.has(n)) this.#edges.set(n, []);
    this.#edges.get(from)?.push({ from, to, weight });
    return this;
  }

  neighbors(node: N): readonly Edge<N>[] {
    return this.#edges.get(node) ?? [];
  }

  *walk(start: N, order: "depth" | "breadth" = "breadth"): Generator<N, void, undefined> {
    const seen = new Set<N>();
    const queue: N[] = [start];
    for (let node = queue.shift(); node !== undefined; node = order === "depth" ? queue.pop() : queue.shift()) {
      if (seen.has(node)) continue;
      seen.add(node);
      yield node;
      queue.push(...this.neighbors(node).map(e => e.to));
    }
  }

  shortest(from: N, to: N): { cost: number; path: N[] } | null {
    const done = new Map<N, { cost: number; via: N | null }>();
    const heap = new Heap<{ node: N; cost: number; via: N | null }>((a, b) => a.cost - b.cost, [{ node: from, cost: 0, via: null }]);
    for (let top = heap.pop(); top; top = heap.pop()) {
      const { node, cost, via } = top;
      if (done.has(node)) continue;
      done.set(node, { cost, via });
      if (node === to) break;
      for (const e of this.neighbors(node)) heap.push({ node: e.to, cost: cost + e.weight, via: node });
    }
    const end = done.get(to);
    if (!end) return null;
    const path: N[] = [];
    for (let n: N | null = to; n !== null; n = done.get(n)?.via ?? null) path.unshift(n);
    return { cost: end.cost, path };
  }
}

const g = Graph.of([["a", "b", 1], ["b", "c", 2], ["a", "c", 5]]);
const found = g.shortest("a", "c");
console.log(found?.cost.toFixed(), found?.path.join(" -> ") ?? "none");
console.log([...g.walk("a", "depth")].map(n => n.toUpperCase()));
console.log(new Heap<number>((a, b) => a - b, [3, 1, 2]).push(0).size);
