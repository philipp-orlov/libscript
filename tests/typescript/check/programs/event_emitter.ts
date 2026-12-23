// Typed events: the map of events gives the type of each listener.
type EventMap = Record<string, unknown[]>;
type Handler<A extends unknown[]> = (...args: A) => void;

class Emitter<E extends EventMap> {
  private readonly handlers: { [K in keyof E]?: Set<Handler<E[K]>> } = {};

  on<K extends keyof E>(event: K, handler: Handler<E[K]>): this {
    const set = this.handlers[event] ?? new Set<Handler<E[K]>>();
    set.add(handler);
    this.handlers[event] = set;
    return this;
  }

  off<K extends keyof E>(event: K, handler: Handler<E[K]>): boolean {
    return this.handlers[event]?.delete(handler) ?? false;
  }

  once<K extends keyof E>(event: K): Promise<E[K]> {
    return new Promise(resolve => {
      const handler: Handler<E[K]> = (...args) => {
        this.off(event, handler);
        resolve(args);
      };
      this.on(event, handler);
    });
  }

  emit<K extends keyof E>(event: K, ...args: E[K]): number {
    const set = this.handlers[event];
    if (!set) return 0;
    for (const handler of set) handler(...args);
    return set.size;
  }
}

type SocketEvents = {
  open: [];
  message: [data: string, size: number];
  close: [code: number, reason?: string];
  error: [Error];
};

type Prefixed<E extends EventMap, P extends string> = {
  [K in keyof E & string as `${P}:${K}`]: E[K];
};

class Socket extends Emitter<SocketEvents> {
  #open = false;

  get isOpen(): boolean {
    return this.#open;
  }

  connect(url: URL): void {
    this.#open = url.protocol === "ws:";
    if (this.#open) this.emit("open");
    else this.emit("error", new Error(`bad protocol ${url.protocol}`));
  }

  receive(data: string) {
    return this.emit("message", data, data.length);
  }

  close(code = 1000, reason?: string) {
    this.#open = false;
    this.emit("close", code, reason);
  }
}

const socket = new Socket();
socket
  .on("message", (data, size) => console.log(data.toUpperCase(), size.toFixed()))
  .on("close", (code, reason) => console.log(code + 1, reason?.trim()))
  .on("error", e => console.log(e.message))
  .on("open", () => {});

const bus = new Emitter<Prefixed<SocketEvents, "ws">>();
bus.on("ws:message", (data, size) => data.repeat(size));
bus.emit("ws:close", 1);
bus.emit("ws:close", 1, "done");

async function wait(): Promise<string> {
  const [data, size] = await socket.once("message");
  return data.slice(0, size);
}

wait().then(s => s.length);
socket.connect(new URL("ws://localhost"));
socket.receive("hello");
socket.close();
