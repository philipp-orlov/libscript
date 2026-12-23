// Caches with one interface, a decorator function and statistics.
interface Cache2<K, V> {
  get(key: K): V | undefined;
  set(key: K, value: V): void;
  delete(key: K): boolean;
  readonly size: number;
}

interface Entry<K, V> {
  readonly key: K;
  value: V;
  expires: number;
  newer: Entry<K, V> | null;
  older: Entry<K, V> | null;
}

interface LruOptions<K, V> {
  max: number;
  ttl?: number;
  now?: () => number;
  onEvict?(key: K, value: V, why: "size" | "ttl"): void;
}

class Lru<K, V> implements Cache2<K, V> {
  readonly #map = new Map<K, Entry<K, V>>();
  readonly #options: Required<Omit<LruOptions<K, V>, "onEvict">> & Pick<LruOptions<K, V>, "onEvict">;
  #newest: Entry<K, V> | null = null;
  #oldest: Entry<K, V> | null = null;

  constructor({ max, ttl = Infinity, now = Date.now, ...rest }: LruOptions<K, V>) {
    this.#options = { max, ttl, now, ...rest };
  }

  get size() {
    return this.#map.size;
  }

  get(key: K): V | undefined {
    const entry = this.#map.get(key);
    if (!entry) return undefined;
    if (entry.expires < this.#options.now()) {
      this.#evict(entry, "ttl");
      return undefined;
    }
    this.#unlink(entry);
    this.#link(entry);
    return entry.value;
  }

  set(key: K, value: V): void {
    this.delete(key);
    const { max, ttl, now } = this.#options;
    const entry: Entry<K, V> = { key, value, expires: now() + ttl, newer: null, older: null };
    this.#map.set(key, entry);
    this.#link(entry);
    while (this.size > max && this.#oldest) this.#evict(this.#oldest, "size");
  }

  delete(key: K): boolean {
    const entry = this.#map.get(key);
    if (entry) this.#unlink(entry);
    return this.#map.delete(key);
  }

  #link(entry: Entry<K, V>): void {
    entry.older = this.#newest;
    if (this.#newest) this.#newest.newer = entry;
    this.#newest = entry;
    this.#oldest ??= entry;
  }

  #unlink(entry: Entry<K, V>): void {
    const { newer, older } = entry;
    if (newer) newer.older = older;
    else this.#newest = older;
    if (older) older.newer = newer;
    else this.#oldest = newer;
    entry.newer = entry.older = null;
  }

  #evict({ key, value }: Entry<K, V>, why: "size" | "ttl"): void {
    this.delete(key);
    this.#options.onEvict?.(key, value, why);
  }
}

type Fn<A extends unknown[], R> = (...args: A) => R;

function cached<A extends unknown[], R>(f: Fn<A, R>, cache: Cache2<string, R>): Fn<A, R> & { hits: number; misses: number } {
  const wrapped = (...args: A): R => {
    const key = JSON.stringify(args);
    const hit = cache.get(key);
    if (hit !== undefined) {
      wrapped.hits++;
      return hit;
    }
    wrapped.misses++;
    const value = f(...args);
    cache.set(key, value);
    return value;
  };
  wrapped.hits = 0;
  wrapped.misses = 0;
  return wrapped;
}

const lru = new Lru<string, number>({ max: 2, onEvict: (k, v, why) => console.log(k.length, v.toFixed(), why) });
const power = cached((base: number, exponent: number = 2) => base ** exponent, lru);
console.log(power(2), power(3, 3).toFixed(), power(2), power.hits / (power.hits + power.misses));
console.log(lru.size, lru.get("[2]")?.toFixed());
