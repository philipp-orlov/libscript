// A typed state machine: transitions are checked against the states.
interface MachineConfig<S extends string, E extends { type: string }, C> {
  initial: NoInfer<S>;
  context: C;
  states: {
    [K in S]: {
      entry?: (ctx: C) => void;
      final?: boolean;
      on?: {
        [T in E["type"]]?:
          | NoInfer<S>
          | { target: NoInfer<S>; guard?: (ctx: C, ev: Extract<E, { type: T }>) => boolean; reduce?: (ctx: C, ev: Extract<E, { type: T }>) => C };
      };
    };
  };
}

interface Snapshot<S extends string, C> {
  readonly value: S;
  readonly context: Readonly<C>;
  readonly done: boolean;
  matches<const T extends S>(...values: T[]): this is Snapshot<T, C>;
}

function machine<E extends { type: string }>() {
  return <const S extends string, C>(config: MachineConfig<S, E, C>) => {
    const snapshot = (value: S, context: C): Snapshot<S, C> => ({
      value,
      context,
      done: config.states[value].final ?? false,
      matches: ((...values: S[]) => values.includes(value)) as Snapshot<S, C>["matches"],
    });
    return {
      config,
      start: () => snapshot(config.initial, config.context),
      next(from: Snapshot<S, C>, event: E): Snapshot<S, C> {
        const on = config.states[from.value].on;
        const step = on?.[event.type as E["type"]];
        if (step === undefined) return from;
        if (typeof step === "string") return snapshot(step as S, from.context as C);
        const ev = event as Extract<E, { type: E["type"] }>;
        if (typeof step === "object" && step !== null) {
          if (step.guard && !step.guard(from.context as C, ev)) return from;
          const context = step.reduce ? step.reduce(from.context as C, ev) : (from.context as C);
          config.states[step.target].entry?.(context);
          return snapshot(step.target, context);
        }
        return from;
      },
    };
  };
}

type PlayerEvent =
  | { type: "load"; url: string }
  | { type: "ready"; seconds: number }
  | { type: "play" }
  | { type: "pause" }
  | { type: "seek"; to: number }
  | { type: "fail"; error: Error };

interface PlayerContext {
  url: string | null;
  length: number;
  position: number;
  errors: readonly string[];
}

const player = machine<PlayerEvent>()({
  initial: "idle",
  context: { url: null, length: 0, position: 0, errors: [] } as PlayerContext,
  states: {
    idle: { on: { load: { target: "loading", reduce: (c, e) => ({ ...c, url: e.url }) } } },
    loading: {
      on: {
        ready: { target: "paused", reduce: (c, e) => ({ ...c, length: e.seconds }) },
        fail: { target: "broken", reduce: (c, e) => ({ ...c, errors: [...c.errors, e.error.message] }) },
      },
    },
    paused: {
      on: {
        play: "playing",
        seek: { target: "paused", guard: (c, e) => e.to <= c.length, reduce: (c, e) => ({ ...c, position: e.to }) },
      },
    },
    playing: { on: { pause: "paused", fail: "broken" } },
    broken: { final: true, entry: c => console.error(c.errors.join()) },
  },
});

let state = player.start();
const events: PlayerEvent[] = [
  { type: "load", url: "a.mp3" },
  { type: "ready", seconds: 180 },
  { type: "seek", to: 60 },
  { type: "play" },
];
for (const e of events) state = player.next(state, e);
if (state.matches("playing", "paused")) {
  const v: "playing" | "paused" = state.value;
  console.log(v, state.context.position.toFixed(1));
}
export { player };
