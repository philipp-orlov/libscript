export {};
// A small store with a reducer, middleware and selectors.
type Action<T extends string = string, P = undefined> = P extends undefined ? { type: T } : { type: T; payload: P };

type Reducer<S, A> = (state: S, action: A) => S;
type Listener = () => void;
type Unsubscribe = () => void;

interface Store<S, A> {
  getState(): S;
  dispatch(action: A): A;
  subscribe(listener: Listener): Unsubscribe;
}

type Middleware<S, A> = (api: Pick<Store<S, A>, "getState" | "dispatch">) => (next: (action: A) => A) => (action: A) => A;

function createStore<S, A extends { type: string }>(
  reducer: Reducer<S, A>,
  initial: S,
  ...middleware: Middleware<S, A>[]
): Store<S, A> {
  let state = initial;
  const listeners = new Set<Listener>();
  const store: Store<S, A> = {
    getState: () => state,
    dispatch: action => {
      state = reducer(state, action);
      listeners.forEach(l => l());
      return action;
    },
    subscribe(listener) {
      listeners.add(listener);
      return () => {
        listeners.delete(listener);
      };
    },
  };
  const chain = middleware.map(m => m({ getState: store.getState, dispatch: a => store.dispatch(a) }));
  store.dispatch = chain.reduceRight((next, m) => m(next), store.dispatch);
  return store;
}

type StateOf<R> = { [K in keyof R]: R[K] extends Reducer<infer S, any> ? S : never };
type ActionOf<R> = { [K in keyof R]: R[K] extends Reducer<any, infer A> ? A : never }[keyof R];

function combine<R extends Record<string, Reducer<any, any>>>(reducers: R): Reducer<StateOf<R>, ActionOf<R>> {
  return (state, action) => {
    const next = { ...state };
    for (const key in reducers) {
      next[key] = reducers[key](state[key], action);
    }
    return next;
  };
}

interface Todo {
  readonly id: number;
  text: string;
  done: boolean;
}

type TodoAction =
  | Action<"todo/add", string>
  | Action<"todo/toggle", number>
  | Action<"todo/clear">;
type FilterAction = Action<"filter/set", "all" | "open" | "done">;

const todos: Reducer<Todo[], TodoAction> = (state, action) => {
  switch (action.type) {
    case "todo/add":
      return [...state, { id: state.length + 1, text: action.payload, done: false }];
    case "todo/toggle":
      return state.map(t => (t.id === action.payload ? { ...t, done: !t.done } : t));
    case "todo/clear":
      return state.filter(t => !t.done);
    default:
      return assertNever(action, state);
  }
};

const filter: Reducer<FilterAction["payload"], FilterAction> = (state, action) =>
  action.type === "filter/set" ? action.payload : state;

function assertNever<T>(_: never, fallback: T): T {
  return fallback;
}

const logger: Middleware<unknown, { type: string }> = api => next => action => {
  console.log(action.type, api.getState());
  return next(action);
};

const root = combine({ todos, filter });
const store = createStore(root, { todos: [], filter: "all" });

function select<S, R>(from: { getState(): S }, f: (s: S) => R): R {
  return f(from.getState());
}

store.dispatch({ type: "todo/add", payload: "write tests" });
store.dispatch({ type: "todo/toggle", payload: 1 });
store.dispatch({ type: "todo/clear" });
store.dispatch({ type: "filter/set", payload: "open" });
const open: number = select(store, s => s.todos.filter(t => !t.done).length);
const texts: string[] = select(store, s => s.todos.map(t => t.text));
const stop = store.subscribe(() => console.log(open, texts, logger));
stop();
