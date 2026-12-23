export {};
class Bar<T> {
    num!: number;
    Inferred = pick(new Foo(this)).bar.num;
    Written: number = pick(new Foo(this)).bar.num;
}
declare function pick(x: Foo<any>): Foo<any>;
declare function pick(x: object): string;
class Foo<T> {
    bar!: Bar<T>;
    constructor(bar: Bar<T>) { this.bar = bar; }
}
