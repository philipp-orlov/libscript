declare function make<U>(): PromiseLike<U>;
async function f<T extends number>(): Promise<Awaited<T>> { return await make(); }
async function g<T extends number>(): Promise<Awaited<T>> { return make(); }
async function h<T extends number>(x: Awaited<T>) {
    const a: Awaited<T> = await make();
    const b: Awaited<T> | PromiseLike<Awaited<T>> = make();
    const c: string = await x;
    const d: string = await (null as any as PromiseLike<T>);
}
async function k<T>(): Promise<Awaited<T>> { return await make(); }
