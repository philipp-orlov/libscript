class Stack<T> {
  private items: T[] = [];
  push(...x: T[]): this { this.items.push(...x); return this; }
  pop(): T | undefined { return this.items.pop(); }
  map<U>(f: (x: T) => U): Stack<U> { const s = new Stack<U>(); s.push(...this.items); return s; }
  static of<T>(...x: T[]) { return new Stack<T>().push(...x); }
}
const s = new Stack<number>();
s.push(1, "a").push(2);
s.pop().toFixed();
const t: Stack<string> = s;
Stack.of(1, 2).map(x => x + "").pop()?.toFixed();
Stack.of(1, "a").push(true);
class Named<T extends { name: string }> extends Stack<T> {
  find(n: string) { return this.pop()?.name === n; }
}
new Named<{ nme: string }>();
const n: Stack<{ name: string }> = new Named();
class Num extends Stack<number> { pop(): string { return ""; } }
new Stack().push(1).pop().x;
s.items;
