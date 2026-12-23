class Holder<T> { held!: T }
export class Kept extends Holder<{ e: ({ a: boolean }) => void }> {}
type Take = ({ b: string }) => void;
interface Taker { take({ c: number }): void }
declare function outer({ d: number }): void;
function inner({ e: number }) { return number; }
declare function short({ f }): void;
