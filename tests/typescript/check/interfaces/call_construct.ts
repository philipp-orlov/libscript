interface Fn { (x: number): string; (x: string): number; prop: boolean; new (x: number): Date }
declare const f: Fn;
f(1).length; f("a").toFixed(); f(true); f.prop.foo; new f(1).getTime(); new f("a"); f.call(null, 1);
const g: Fn = Object.assign((x: any) => x, { prop: true });
interface OnlyCall { (): void } interface OnlyNew { new (): object }
declare const oc: OnlyCall; declare const on: OnlyNew;
new oc(); on(); oc.name; on.name.foo;
const x: OnlyNew = oc; const y: OnlyCall = on; const z: OnlyCall = class {};
interface Hybrid { <T>(x: T): T; get<K extends string>(k: K): K }
declare const h: Hybrid;
h(1).toFixed(); h.get(1); h.get("a").foo;
new (null as any as { new (x: number): 1; new (x: string): 2 })(true);
