type Tag<T> = "a" | `${string & T}`;
interface Node1 extends Holder<Tag<Node1>> { size: number; }
interface Holder<T> { value: T; }
