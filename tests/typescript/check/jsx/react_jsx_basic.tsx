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
import { useState, useRef, FC, PropsWithChildren, Component, memo } from "react";
const Btn: FC<{ label: string; onPress(n: number): void }> = ({ label, onPress }) => <button onClick={() => onPress("x")}>{label.foo}</button>;
function App() {
  const [n, setN] = useState(0); const [s, setS] = useState<string | null>(null); const ref = useRef<HTMLInputElement>(null);
  setN("a"); setN(p => p + 1); setN(p => p + "x"); setS(1); ref.current.focus(); ref.current?.focus();
  return <div style={{ color: 1, widht: 1 }}><Btn label="x" onPress={x => x.foo} /><Btn label={1} /><input ref={ref} value={n} /><ul>{[1, 2].map(i => <li key={i}>{i.foo}</li>)}</ul>{s && <span>{s.length}</span>}{new Date()}{{ a: 1 }}</div>;
}
class C extends Component<{ a: number }, { b: string }> { state = { b: 1 }; render() { this.setState({ c: 1 }); this.props.a = 2; return <App x={1} />; } }
<C a={1} ref={c => c?.props.a.foo} />; <C />;
const M = memo(({ x }: { x: number }) => <div>{x}</div>);
<M x="1" />;
<M x={1} key="k" />;
const Bad: FC<{}> = () => ({ a: 1 });
const Ok: FC<PropsWithChildren<{ q: 1 }>> = p => p.children;
<Ok q={1}>a{1}<div /></Ok>;
<Btn label="a" onPress={() => {}}>kid</Btn>;
