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
import * as React from "react"; import type { ComponentProps } from "react";
type DivP = ComponentProps<"div">;
const p: DivP = { id: 1 };
const Ctx = React.createContext({ user: "a" });
<Ctx.Provider value={{ user: 1 }} />; <Ctx.Provider value={{ user: "x" }}><div /></Ctx.Provider>;
React.useContext(Ctx).user.foo;
function Poly<E extends "div" | "input">({ as, ...rest }: { as: E } & ComponentProps<E>) { return <div />; } <Poly as="input" value="x" />;
<Poly as="div" value="x" />;
<Poly as="ul" />;
React.useEffect(() => { return 1; }, []);
React.useEffect(async () => {});
React.useEffect(() => () => {});
const El = "div" as keyof React.JSX.IntrinsicElements;
<El />;
async function Server() { return <div />; } <Server />;
const N: React.ReactNode = <div>{[1, "a", null, <br />]}</div>;
function Rest({ a, ...r }: { a: 1; id: string }) { return <div {...r} {...a} aria-label={1} />; } <React.Fragment key="x"><div /></React.Fragment>; <React.Fragment foo="x" />;
