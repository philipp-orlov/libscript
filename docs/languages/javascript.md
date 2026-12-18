# JavaScript

libscript's JavaScript is most of the language people write by hand. This
page is the contract: if something is listed as supported it has a test in
`tests/javascript/test_language.cpp` or `tests/javascript/test_builtins.cpp`.
A JavaScript source is one the host names with a `.js`, `.mjs` or `.cjs`
extension, passes with `Language::JavaScript`, or runs in a context whose
`Options::language` says so. It goes through the ECMAScript lexer and parser
that TypeScript also uses, with the TypeScript syntax switched off, and
straight into the vm core's compiler ([vm-core.md](../vm-core.md)); nothing is
type-checked.

## Syntax

**Declarations.** `var`, `let`, `const`, function declarations (hoisted to the
top of their function), class declarations. `using` and `await using` declare
a constant whose `[Symbol.dispose]` or `[Symbol.asyncDispose]` method runs when
its block, function body or loop pass ends, the last declared first; an error
of a disposer over an earlier error is a `SuppressedError`.

**Literals.** Decimal, hex (`0x`), octal (`0o`), binary (`0b`) and exponent
numbers with `_` separators; single- and double-quoted strings with `\n`,
`\xNN`, `\uNNNN` and `\u{...}` escapes; template literals with `${}`
substitution, tagged templates; array and object literals with shorthand properties, computed
keys, methods, getters, setters and `...` spread.

**Operators.** The full set: `+ - * / % **`, `= += -= *= /= %= **=`,
`&& || ?? ! & | ^ ~ << >> >>>` and their assignment forms, `&&= ||= ??=`,
`== != === !== < <= > >=`, `? :`, `,`, `typeof`, `void`, `delete`, `in`,
`instanceof`, `++`/`--` in both positions, `?.` for optional member access,
index and call.

**Functions.** Declarations, expressions, arrow functions with expression or
block bodies, default parameters, rest parameters, spread at call sites,
closures, `arguments` in non-arrow functions. Generators, async functions,
async generators and `new.target`.

**Classes.** `class`, `extends`, `constructor`, instance and static methods,
getters and setters, instance and static fields, `super.member` and `super()`,
computed method names and accessors, private members (`#x`), static blocks.

**Destructuring.** Array and object patterns in declarations, assignments,
parameters and `for..of` heads, with defaults, nesting, holes and `...rest` for
both arrays and objects.

**Statements.** `if`/`else`, `for`, `for..in`, `for..of`, `for await`, `while`, `do..while`, `with` (sloppy code only),
`switch` with fallthrough, `break`/`continue` with and without labels,
`return`, `throw`, `try`/`catch`/`finally` with an optional catch binding,
blocks, `debugger` (a no-op), automatic semicolon insertion.

**Iteration.** The iterator protocol throughout: `for..of`, spread, array and
object destructuring, `Array.from` and the `Map`/`Set` constructors all go
through `Symbol.iterator`, and any object that implements it participates.

## The standard library

| Global | Members |
|---|---|
| `Object` | `keys` `values` `entries` `fromEntries` `assign` `create` `freeze` `isFrozen` `preventExtensions` `is` `defineProperty` `getOwnPropertyDescriptor` `getOwnPropertyNames` `getPrototypeOf` `setPrototypeOf`; prototype: `hasOwnProperty` `isPrototypeOf` `propertyIsEnumerable` `toString` `valueOf` |
| `Function` | `new Function(...)` when the host allows it; prototype: `call` `apply` `bind` `toString` `[Symbol.hasInstance]` |
| `Array` | `isArray` `from` `fromAsync` `of`; prototype: `push` `pop` `shift` `unshift` `splice` `slice` `concat` `join` `reverse` `fill` `sort` `at` `indexOf` `lastIndexOf` `includes` `find` `findIndex` `forEach` `map` `filter` `some` `every` `reduce` `reduceRight` `flat` `flatMap` `keys` `values` `entries` `toString` |
| `String` | `fromCharCode` `fromCodePoint`; prototype: `charAt` `charCodeAt` `codePointAt` `at` `concat` `indexOf` `lastIndexOf` `includes` `startsWith` `endsWith` `slice` `substring` `substr` `toUpperCase` `toLowerCase` `trim` `trimStart` `trimEnd` `repeat` `padStart` `padEnd` `split` `replace` `replaceAll` `localeCompare` `normalize` `toString` `valueOf` |
| `Number` | `MAX_SAFE_INTEGER` `MIN_SAFE_INTEGER` `MAX_VALUE` `MIN_VALUE` `EPSILON` `POSITIVE_INFINITY` `NEGATIVE_INFINITY` `NaN` `isInteger` `isSafeInteger` `isFinite` `isNaN` `parseInt` `parseFloat`; prototype: `toString(radix)` `toFixed` `toPrecision` `toExponential` `valueOf` |
| `Boolean` | prototype: `toString` `valueOf` |
| `Math` | `PI` `E` `LN2` `LN10` `LOG2E` `LOG10E` `SQRT2` `SQRT1_2`, `abs` `floor` `ceil` `round` `trunc` `sign` `sqrt` `cbrt` `exp` `expm1` `log` `log2` `log10` `log1p` `sin` `cos` `tan` `asin` `acos` `atan` `atan2` `sinh` `cosh` `tanh` `pow` `hypot` `fround` `f16round` `max` `min` `random` `sumPrecise` |
| `JSON` | `parse(text, reviver)`, where the reviver gets the source text of a primitive value as `context.source`; `stringify(value, replacer, space)`, honoring `toJSON`; `rawJSON` `isRawJSON` |
| `Map`, `Set` | `size` `get` `set` `add` `has` `delete` `clear` `forEach` `keys` `values` `entries` `[Symbol.iterator]`, with SameValueZero keys; `Set.prototype` `union` `intersection` `difference` `symmetricDifference` `isSubsetOf` `isSupersetOf` `isDisjointFrom` |
| `Symbol` | `Symbol(description)` `Symbol.for` `Symbol.keyFor`, `iterator` `asyncIterator` `toPrimitive` `toStringTag` `hasInstance` `dispose` `asyncDispose`, `description`, `toString` |
| `Promise` | `resolve` `reject` `all` `allSettled` `any` `race` `allKeyed` `allSettledKeyed` `withResolvers` `try`, for subclasses too; prototype: `then` `catch` `finally` |
| `Error` | `Error` `TypeError` `RangeError` `SyntaxError` `ReferenceError` `EvalError` `URIError` `InternalError` `AggregateError` `SuppressedError`, each with `name`, `message` and `stack` (an accessor of `Error.prototype`: an error has no `stack` property of its own until one is assigned; with `Context::Options::ownErrorStack` each error has a `stack` data property of its own, as in JavaScriptCore and V8); `Error.isError` `Error.captureStackTrace` |
| `DisposableStack` `AsyncDisposableStack` | `use` `adopt` `defer` `move` `disposed`, `dispose` and `[Symbol.dispose]`, `disposeAsync` and `[Symbol.asyncDispose]`; `Iterator.prototype[Symbol.dispose]` and the async iterators' `[Symbol.asyncDispose]` |
| `Date` | `now` `parse` `UTC`; prototype: every `get`/`set` method, local and UTC, `getTimezoneOffset` `getYear` `setYear` `toString` `toDateString` `toTimeString` `toUTCString` `toGMTString` `toISOString` `toJSON` `toLocaleString` `toLocaleDateString` `toLocaleTimeString` (en-US) `valueOf` `[Symbol.toPrimitive]` |
| `WeakMap` `WeakSet` | `get` `set` `has` `delete` `add` `getOrInsert` `getOrInsertComputed`; truly weak, values kept on their keys |
| `WeakRef` `FinalizationRegistry` | `deref`; `register` `unregister`, the callback |
| `RegExp` | literals and `new RegExp`, flags `dgimsuvy`; `exec` `test` `toString` `compile`, `[Symbol.match]` `[Symbol.matchAll]` `[Symbol.replace]` `[Symbol.search]` `[Symbol.split]`, `RegExp.escape`, the legacy `RegExp.$1` statics; `String.prototype` `match` `matchAll` `search` `replace` `replaceAll` `split` hand over to it |
| `BigInt` | literals `1n`, arithmetic of any size, `asIntN` `asUintN`; prototype: `toString(radix)` `toLocaleString` `valueOf` |
| `ArrayBuffer`, `SharedArrayBuffer` | resizable, `transfer`, `slice`, `isView`, `detached` |
| typed arrays | all twelve kinds with `Float16Array`; every `%TypedArray%.prototype` method; `Uint8Array.fromBase64` `fromHex` and `toBase64` `toHex` |
| `DataView`, `Atomics` | every getter and setter; every `Atomics` function with `waitAsync`: `wait` blocks the thread until `notify` wakes it from a context that shares the buffer's bytes |
| `Proxy`, `Reflect` | every trap with its invariants, `Proxy.revocable`; every `Reflect` method |
| `Iterator` | `from` `concat` `zip` `zipKeyed`; prototype: `map` `filter` `take` `drop` `flatMap` `reduce` `toArray` `forEach` `some` `every` `find` `includes` `join` `chunks` `windows` |
| `console` | `log` `info` `debug` `trace` `warn` `error`, routed through the host print handler |
| globals | `globalThis` `undefined` `NaN` `Infinity` `parseInt` `parseFloat` `isNaN` `isFinite` `structuredClone` `encodeURI` `encodeURIComponent` `decodeURI` `decodeURIComponent` `escape` `unescape`, and `eval` when the host allows it |

## Semantics worth knowing

- **Numbers are IEEE-754 doubles** and print exactly as the specification says,
  including `0.1 + 0.2 === 0.30000000000000004`, `1e21`, and `1e-7`.
- **Strings are UTF-16**, so `length`, indexing and `charCodeAt` agree with a
  browser. Conversion to and from UTF-8 happens only at the C++ boundary. Case
  conversion covers ASCII and Latin-1.
- **`for (let i ...)` gives each iteration its own binding**, so closures made
  in a loop capture the value of that iteration; `var` behaves the classic way.
- **Arrow functions have no `this` of their own** and inherit it, along with
  `super`, from the enclosing method.
- **Arrays are dense, with holes.** Assigning more than 2^24 elements past the
  end makes the array sparse: it works as the language says, but more slowly,
  and stays sparse. Deleting an element leaves a hole.
- **`let`, `const` and `class` at the top of a script are no properties of
  the global object.** They are bindings of the script scope: every later
  script of the context sees them, and a read before the declaration runs is
  a `ReferenceError`. A host reads them with `eval`, not through the global
  object. A later script may declare such a name again
  (`Context::Options::redeclare`, on by default, for a host that runs one
  snippet after the other); with the option off this is the `SyntaxError`
  that the language asks for.
- **Sloppy code and strict code both run.** A `"use strict"` directive, a class
  body and a module make code strict. In strict code an assignment to an
  undeclared name is a `ReferenceError`, a write to a non-writable property is
  a `TypeError`, `this` of a plain call is `undefined`, and `with` is a
  `SyntaxError`. In sloppy code the first makes a global and the second does
  nothing.

- **A big program's functions are compiled when first called.** Past 64 KiB
  of source, a plain function's body waits for its first call, so a library
  that is loaded but mostly unused costs about its parse. A compile-time
  mistake in such a function shows as a `SyntaxError` of the call; see
  [limitations](../limitations.md).
- **Numbers from the host may carry any numeric tag.** `Value(42)` is an `Int`
  and `Value(u'A')` a `Char` when the host makes them; a JavaScript program
  sees both as numbers (`typeof` says `"number"`, `'A'` is `65`). Every number
  the program itself produces is a `Double`.
- **A `void` host function returns `undefined`,** and a missing argument to a
  host function reads as `undefined`.

## Intl

`Intl` (ECMA-402) uses the ICU library of the system. The engine does not
link ICU and carries no locale data. It loads ICU (version 68 or later) at
the first read of `Intl` or the first call of a locale method:
`libicuuc` and `libicui18n` on Linux, `libicucore` on macOS, `icu.dll` on
Windows.

- These are there: `Collator`, `DateTimeFormat`, `DisplayNames`,
  `DurationFormat`, `ListFormat`, `Locale`, `NumberFormat`, `PluralRules`,
  `RelativeTimeFormat`, `Segmenter`, `getCanonicalLocales` and
  `supportedValuesOf`.
- The locale methods use it: `toLocaleString` of `Number`, `BigInt`, `Date`,
  `Array` and the typed arrays, `toLocaleDateString`, `toLocaleTimeString`,
  `localeCompare`, `toLocaleUpperCase` and `toLocaleLowerCase`.
- The default locale is `en-US`.
- On a system with no ICU, `Intl` is `undefined`. The locale methods then
  give the plain form, and `localeCompare` compares code units.
- The CMake option `SCRIPT_INTL=OFF` builds the engine without `Intl`.

The natives are in `src/vm/intl/natives.cpp`. The rest is JavaScript text in
the engine, `src/vm/intl/intl.js`. The engine compiles the text at the first
use of `Intl`. A host can give an image of the text
(`script::setBuiltinImage`, see [compilation.md](../compilation.md)): the
first use then does not parse and does not compile.

## Temporal

`Temporal` is there: `Instant`, `Duration`, `PlainDate`, `PlainTime`,
`PlainDateTime`, `PlainYearMonth`, `PlainMonthDay`, `ZonedDateTime`,
`Temporal.Now` and `Date.prototype.toTemporalInstant`.

- The engine makes `Temporal` at the first read of the global, or at the
  first call of `toTemporalInstant`. A program that does not use it pays
  nothing.
- The calendars `iso8601`, `gregory`, `buddhist`, `roc`, `japanese`,
  `hebrew` and `indian` need no ICU. The calendars `chinese`, `dangi`,
  `coptic`, `ethiopic`, `ethioaa`, `persian`, `islamic-civil`,
  `islamic-tbla` and `islamic-umalqura` come from the ICU library of the
  system. On a system with no ICU, they give a `RangeError`.
- The time zones `UTC` and the offsets, such as `+05:30`, need no ICU. The
  named time zones (`Europe/Berlin`) come from the ICU library of the
  system, as `Intl` does. On a system with no ICU, a named time zone gives a
  `RangeError` and the time zone of `Temporal.Now` is `UTC`.
- `Temporal.Now` gives the time to the millisecond.
- `toLocaleString` formats with `Intl`. `Intl.DateTimeFormat` takes the
  `Temporal` objects other than `ZonedDateTime` and `Duration`, and
  `Intl.DurationFormat` takes a `Duration`. On a system with no ICU,
  `toLocaleString` gives the ISO 8601 text.
- The CMake option `SCRIPT_TEMPORAL=OFF` builds the engine without
  `Temporal`.

All of it is JavaScript text in the engine: `src/vm/temporal/temporal.js`
(the operations), `temporal_calendar.js` (the calendars) and
`temporal_types.js` (the classes).

## ShadowRealm

`new ShadowRealm()` makes a realm: a global object with the built-in objects of the language and nothing of the host.
`evaluate(sourceText)` runs the text there as an indirect `eval` does. `importValue(specifier, exportName)` gives a
promise of one export of a module.

- No object crosses between the two realms. A primitive value goes as it is. A function goes as a wrapped function,
  which wraps its arguments and its result in the same way. Any other object is a TypeError.
- What the text or a wrapped function throws is a TypeError of the realm of the caller.
- `evaluate` compiles a string: it is an `EvalError` until `Context::Options::runtimeCode` is on.
- The host loads modules. `Context::setShadowRealmHandler` is called for each new shadow realm. `importValue` calls
  `%module.import(specifier)` of the realm's global object, as `import(specifier)` in a script does. Without a
  `%module` there, the promise is rejected.
- A context has room for 256 realms at a time. A shadow realm goes when no ShadowRealm object and no wrapped function
  of a realm that lives holds it, and no job of its own waits.

## What is not there yet

These are not there:

- Threads in a program: a context has one thread. A host shares the bytes of a
  `SharedArrayBuffer` between contexts (`Value::shareBytes`,
  `Context::newSharedArrayBuffer`) and runs each on a thread of its own.
- `caller` and `arguments` of a sloppy function: both give `undefined`. The
  engine keeps no record of the caller of a function.

These have limits:

- **An object that `typeof` calls `undefined`** (the `[[IsHTMLDDA]]` slot of
  Annex B, for `document.all` of a browser). A host makes one with
  `Context::newHtmlDDA` in a context with `Context::Options::htmlDDA`. The
  object is false as a boolean and `== null` is true of it. Such a context
  interprets everything: compiled code does not know that object.
- **Tail calls.** The interpreter makes a tail call in strict code: a call
  whose result the function returns at once, with no `try` block around it.
  Compiled code makes no tail calls. A function that a chain of 16 tail
  calls reaches stays in the interpreter, so a deep chain does not fill the
  stack. A function that was compiled before such a chain started keeps its
  compiled code, and a deep chain through it is a `RangeError`.
- **The properties of strings in a regular expression** (`\p{RGI_Emoji}` and
  the six others, with the `v` flag) take their members from the tables of
  the engine, which are those of Unicode 17. A build without the tables
  (`SCRIPT_UNICODE_PROPERTIES` off) has no such property: it is a
  `SyntaxError` there.
- **Modules.** A host that calls the function of a module only when the
  module runs gives a module of a cycle a `ReferenceError` when it calls a
  function of a module that has not started. With `ModuleInfo::twoStep` the
  function is a generator function: the call of it makes the function
  declarations and the exports, and the first `next()` runs the module. The
  command-line tool links its modules that way.
- **A class in sloppy code.** The body of a class is strict code. The
  `extends` expression and the computed keys of a class run with the
  strictness of the code around the class: a store that fails there is silent
  in sloppy code.
- **A store through `super`** (`super.x = v`, `super[k] = v`) reads the
  prototype of the home object after it evaluates the right side, not before.
- **The source of one `eval` or `Function` call** has a limit, which is the
  size of the memory pool of the parser (two million empty blocks fit, four
  million do not); past it the call is a `RangeError`.

These are there, from proposals:

- `import defer` and source phase imports (the tool's loader has no source
  of a module to give, so `import source` is a `SyntaxError` there), and
  `import` of text and bytes with `with { type: "text" }`.
- An immutable `ArrayBuffer` (`transferToImmutable`, `sliceToImmutable`).
- Decorators and `accessor` fields, with `Symbol.metadata`. A decorator is
  called with the object of `@a.b` as `this`. TypeScript source has no
  decorators and no `accessor` fields yet. A function that makes a class
  with decorators, and the function that runs the decorated fields of an
  instance, do not get optimized code.

Modules are there. The engine compiles a module (`Context::compileModule`)
and its host links it: the host finds the files, and gives `import()` and
`import.meta` their meaning. The command-line tool is such a host: it runs a
`.mjs` file, or any file with `--module`, as a module and loads what it
imports from the file system.

`eval` and `new Function` are there for a host that asks for them with
`Context::Options::runtimeCode`; by default the engine runs only the source its host
gives it, and both are an `EvalError`. The command-line tool turns them on (`--no-eval`
turns them off). A function that calls `eval` directly keeps all its variables in
cells, where the compiled string finds them, and runs in the interpreter. A `var` that
such a string declares in sloppy code is a variable of the function that called `eval`
(or a property of the global object), and it hides a variable of that name of a
function around the caller. An indirect `eval` (`(0, eval)(s)`, `eval?.(s)`) runs
its string as eval code of the global scope.

A generator's or async function's loops run in native code, in the coroutine's
own frame; each `yield` and `await` hands the frame back to the interpreter,
which suspends it. A coroutine with a `finally`, and a derived class
constructor, run in the interpreter. A `for-of` runs in native code only over a
plain array, whose iterator has nothing to close.

A regular expression runs in a matcher of its own, which backtracks on its own stack
and interprets a small instruction set: it has no native code, and that is the widest
remaining gap to engines that do. A Compact build leaves out the 43 KB of tables behind
`\p{...}`; a pattern that names a property is then a syntax error, apart from `Any`
and `ASCII`.

## What is not JavaScript

The parser is shared with TypeScript, so it knows the TypeScript syntax and
refuses it here, where JavaScript would: type annotations (`let x: number`),
`as` and `satisfies`, the non-null `!`, generics on functions, classes and call
sites, `enum` and `const enum`, `interface`, `type` aliases, `namespace`,
`declare`, `abstract`, `implements`, the access modifiers `public`,
`private`, `protected`, `readonly` and `override`, constructor parameter
properties, optional members and parameters (`x?`), definite assignment
(`x!`), index signatures, and bodyless method signatures in a class. Each is a
`SyntaxError`.

The TypeScript contextual keywords are ordinary names in JavaScript: `let type
= 1, interface = 2, as = 3;` is fine, and `a < b > (1)` is two comparisons, not
a generic call.

## The host, from JavaScript

A class the host declared with `hostClass` is an object on the global scope
holding functions; one bound with `Class<T>` is a constructor function with a
prototype, so `new Vec2(3, 4)`, `v.X = 10`, `v.Length`, `Vec2.Unit()` and
`v instanceof Vec2` all work. An instance the host or C# handed over reads its
members through the same prototype but has no own properties of its own. See
[../embedding.md](../embedding.md).

For what is deliberately absent, see [../limitations.md](../limitations.md).
