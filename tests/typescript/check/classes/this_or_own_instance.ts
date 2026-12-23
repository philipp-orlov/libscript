interface Builder { next(): Builder; }
declare const flag: boolean;
class Impl {
    again() { return flag ? this : new Builder(); }
    next() { return this.again(); }
}
const Builder: new () => Builder = Impl;
export {};
