// @strict: true
// @target: es2022
// Types that need themselves. Each of these once made the checker run without end.

// the type of the loop variable
function loop() {
  for (const item of item.list) {
    item.next();
  }
}

// a pattern that is read in its own initializer
const [first, second = first] = [() => first, undefined] as const;

// an error whose text needs the expression that has the error
const again = () => 42 satisfies typeof again;

// a loop whose head throws
function head(v: 0 | 1) {
  try {
    for ((function () { throw new Error(""); })(); v; v++) {
      console.log(v);
    }
  } catch {}
  for (const x of (function () { throw new Error(""); })()) {
    console.log(x);
  }
  return v;
}

// a name in "as" that is the keys of the type itself
type Paths<T extends object> = {
  [K in keyof T as K extends string ? (T[K] extends object ? `${K}.${keyof Paths<T[K]> & string}` : K) : never]: 1;
};
const paths: Paths<{ id: number; home: { street: string } }> = { id: 1, "home.street": 1, "home.town": 1 };

// a text that doubles at each step
type Previous<N extends number> = N extends 3 ? 2 : N extends 2 ? any : 0;
type Double<N extends number, S extends string> = N extends 0 ? S : Double<Previous<N>, `${S}_${S}`>;
type Long = { [P in Double<3, "a"> as `${P}!`]: 1 };

// a constraint that expands
type Put<E, T extends unknown[]> = T extends unknown ? (((a: E, ...r: T) => void) extends (...a: infer R) => void ? R : never) : never;
type Only<T, U> = (T extends U ? (U extends T ? T : never) : never) & string;
type Tuple<T, U = T> = { 0: [T]; 1: Put<T, Tuple<Only<U, T>, { a: 1 }>> }[U extends T ? 0 : 1];

// many ways to one base type
interface L0 { a: 1 }
interface A1 extends L0 {} interface B1 extends L0 {} interface L1 extends A1, B1 {}
interface A2 extends L1 {} interface B2 extends L1 {} interface L2 extends A2, B2 {}
interface A3 extends L2 {} interface B3 extends L2 {} interface L3 extends A3, B3 {}
interface Circle extends L3, Circle {}

// a part of a tuple that is longer than the tuple
declare function rest<T extends unknown[], U extends unknown[]>(f: (...a: [...T, ...U]) => void, ...head: T): (...a: U) => void;
const curried = rest((a: string, b: number) => {}, "x", 1, true);
