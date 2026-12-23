interface Co<T> { get(): T }
interface Contra<T> { set: (x: T) => void }
interface Inv<T> { get(): T; set: (x: T) => void }
interface Bi<T> { set(x: T): void }
interface Phantom<T> {}
interface Animal { name: string } interface Dog extends Animal { bark(): void }
declare let coA: Co<Animal>, coD: Co<Dog>, ctA: Contra<Animal>, ctD: Contra<Dog>, inA: Inv<Animal>, inD: Inv<Dog>, biA: Bi<Animal>, biD: Bi<Dog>, phA: Phantom<Animal>, phS: Phantom<string>;
coA = coD; coD = coA;
ctA = ctD; ctD = ctA;
inA = inD; inD = inA;
biA = biD; biD = biA;
phA = phS; phS = phA;
declare let nest1: Co<Contra<Animal>>, nest2: Co<Contra<Dog>>;
nest1 = nest2; nest2 = nest1;
declare let cb: Contra<Contra<Animal>>, cb2: Contra<Contra<Dog>>;
cb = cb2; cb2 = cb;
