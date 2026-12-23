declare function take(x: never): void;
take([1, 2] as const);
const direct: never = [1, 2] as const;
const nested: never = { a: [1] } as const;
const plain: never = [1, "a"];
declare function generic<T extends never>(x: T): void;
generic([1] as const);
const mutable: number[] = [1] as const;
const frozen: readonly number[] = ["a"] as const;
