// @jsx: react-jsx
// @filename: node_modules/react/package.json
{ "name": "react", "version": "19.0.0", "types": "index.d.ts", "exports": { ".": "./index.d.ts", "./jsx-runtime": "./jsx-runtime.d.ts", "./jsx-dev-runtime": "./jsx-runtime.d.ts" } }
// @filename: node_modules/react/index.d.ts
export = React;
export as namespace React;
declare namespace React {
  type Key = string | number;
  type ReactNode = ReactElement | string | number | boolean | null | undefined | ReactNode[];
  interface ReactElement<P = any> { type: any; props: P; key: Key | null }
  interface FunctionComponent<P = {}> { (props: P): ReactNode; displayName?: string }
  type FC<P = {}> = FunctionComponent<P>;
  type PropsWithChildren<P = unknown> = P & { children?: ReactNode };
  class Component<P = {}, S = {}> { constructor(props: P); readonly props: Readonly<P>; state: Readonly<S>; setState(s: Partial<S>): void; render(): ReactNode; }
  interface RefObject<T> { current: T }
  type Ref<T> = ((x: T | null) => void) | RefObject<T | null> | null;
  interface ChangeEvent<T> { target: T }
  interface DOMAttributes<T> { key?: Key | null; children?: ReactNode; onClick?: (e: { currentTarget: T }) => void; onChange?: (e: ChangeEvent<T>) => void }
  interface HTMLAttributes<T> extends DOMAttributes<T> { id?: string; className?: string; style?: { color?: string; width?: number }; "aria-label"?: string }
  interface InputHTMLAttributes<T> extends HTMLAttributes<T> { value?: string; disabled?: boolean; type?: "text" | "checkbox" }
  function useState<S>(init: S | (() => S)): [S, (v: S | ((p: S) => S)) => void];
  function useRef<T>(v: T): RefObject<T>; function useRef<T>(v: T | null): RefObject<T | null>;
  function useEffect(f: () => void | (() => void), deps?: readonly unknown[]): void;
  function memo<P extends object>(c: FC<P>): FC<P>;
  function createContext<T>(d: T): { Provider: FC<{ value: T; children?: ReactNode }> }; function useContext<T>(c: { Provider: FC<{ value: T; children?: ReactNode }> }): T;
  const Fragment: FC<{ children?: ReactNode }>;
  type ComponentProps<T extends keyof JSX.IntrinsicElements | FC<any>> = T extends FC<infer P> ? P : T extends keyof JSX.IntrinsicElements ? JSX.IntrinsicElements[T] : {};
  namespace JSX {
    type ElementType = string | FC<any> | (new (props: any) => Component<any, any>);
    interface Element extends ReactElement {}
    interface ElementClass extends Component<any> {}
    interface ElementAttributesProperty { props: {} }
    interface ElementChildrenAttribute { children: {} }
    interface IntrinsicAttributes { key?: Key | null }
    interface IntrinsicClassAttributes<T> { ref?: Ref<T> }
    interface IntrinsicElements { div: HTMLAttributes<HTMLDivElement> & { ref?: Ref<HTMLDivElement> }; input: InputHTMLAttributes<HTMLInputElement> & { ref?: Ref<HTMLInputElement> }; li: HTMLAttributes<HTMLLIElement>; ul: HTMLAttributes<HTMLUListElement>; button: HTMLAttributes<HTMLButtonElement>; span: HTMLAttributes<HTMLSpanElement> }
  }
}
// @filename: node_modules/react/jsx-runtime.d.ts
import * as React from "react";
export namespace JSX {
  type ElementType = React.JSX.ElementType; interface Element extends React.JSX.Element {} interface ElementClass extends React.JSX.ElementClass {}
  interface ElementAttributesProperty extends React.JSX.ElementAttributesProperty {} interface ElementChildrenAttribute extends React.JSX.ElementChildrenAttribute {}
  interface IntrinsicAttributes extends React.JSX.IntrinsicAttributes {} interface IntrinsicClassAttributes<T> extends React.JSX.IntrinsicClassAttributes<T> {} interface IntrinsicElements extends React.JSX.IntrinsicElements {}
}
export function jsx(...a: any[]): any; export function jsxs(...a: any[]): any; export const Fragment: any;
// @filename: app.tsx
type Item = { id: number; label: string; done?: boolean };
function useState<T>(init: T | (() => T)): [T, (x: T | ((old: T) => T)) => void] { return null!; }
function useMemo<T>(f: () => T, deps: readonly unknown[]): T { return f(); }
function Row({ item, onToggle }: { item: Item; onToggle(id: number): void }) {
  return <div className={item.label} onClick={() => onToggle(item.id)}>{item.label}{item.done ? "x" : null}</div>;
}
export function App(props: { initial: Item[]; title?: string }) {
  const [items, setItems] = useState(props.initial);
  const [filter, setFilter] = useState<"all" | "open">("all");
  const shown = useMemo(() => items.filter(i => filter === "all" || !i.done), [items, filter]);
  setItems(old => old.map(i => ({ ...i, done: !i.done })));
  setItems(old => old.map(i => ({ ...i, id: "x" })));
  setFilter("closed");
  return (
    <div className={props.title.trim()}>
      {shown.map(i => <Row key={i.id} item={i} onToggle={id => id.foo} />)}
      {shown.map(i => <Row key={i.id} item={i.id} />)}
      <Row item={{ id: 1 }} onToggle={() => { }} />
      <App initial={[]} titel="x" />
      <span>{items.length.foo}</span>
    </div>
  );
}
