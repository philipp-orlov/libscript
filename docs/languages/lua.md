# Lua

libscript's Lua is Lua 5.4 with numbers as doubles and without coroutines. It has metatables, closures, multiple
results, varargs, `goto`, `<close>` variables and most of the standard library, Lua patterns included. If this page
lists something as supported, a test in `tests/lua/` holds it. A Lua source has a `.lua` name, comes with
`Language::Lua`, or runs in a context whose `Options::language` is `Lua`.

Lua runs on the vm core, as JavaScript and Python do. The front end parses Lua and lowers it directly to the ECMAScript
syntax tree. There is no Lua interpreter and no Lua object model of its own. A table is an engine array, a function is
a function, and a string is an engine string. So a value crosses to JavaScript, Python or the host with no
conversion. The notes at the end of this page tell where that shows.

## Syntax

All of Lua 5.4:

* Statements: `local`, multiple assignment (`a, b = b, a`), `do`, `while`, `repeat ... until` (the condition
  sees the body's locals), `if`/`elseif`/`else`, numeric and generic `for`, `function` (with `a.b.c:m` names),
  `local function`, `return`, `break`, `goto` and `::labels::`.
* Attributes: `<const>` and `<close>`. A `<close>` value's `__close` runs when its block ends, also by an error.
* Expressions: all operators with Lua's priorities, including `//`, `^`, `..`, `#` and the bitwise operators
  (`& | ~ << >> ~`). Also table constructors, varargs (`...`), method calls (`o:m()`) and the call forms
  `f{...}` and `f'str'`.
* Literals: decimal and hex numbers, hex floats (`0x1p4`), all string escapes (`\x`, `\ddd`, `\z`, `\u{...}`),
  long strings (`[==[ ... ]==]`), and long comments. A first line that starts with `#` is skipped.

A chunk is a vararg function, and `eval` gives what it returns. A source that is one expression gives its value, as
in the `lua` REPL: `ctx.eval("6 * 7")` is 42. A chunk that returns several values gives the host an array.

## Library

| Module | Functions |
| --- | --- |
| basic | `print` `type` `tostring` `tonumber` (with a base) `ipairs` `pairs` (with `__pairs`) `next` `select` `rawget` `rawset` `rawequal` `rawlen` `setmetatable` `getmetatable` (with `__metatable`) `assert` `error` (with a level) `pcall` `xpcall` `collectgarbage` `_G` `_VERSION` |
| `string` | `find` `match` `gmatch` `gsub` (string, table or function replacement) `len` `sub` `upper` `lower` `rep` `reverse` `byte` `char` `format` |
| `table` | `insert` `remove` `concat` `unpack` `pack` `sort` (with a comparator) `move` |
| `math` | `abs` `ceil` `floor` `sqrt` `exp` `log` (with a base) `sin` `cos` `tan` `asin` `acos` `atan` `fmod` `modf` `tointeger` `type` `ult` `max` `min` `random` `randomseed` `pi` `huge` `maxinteger` `mininteger` |
| `utf8` | `char` `charpattern` `codepoint` `len` `codes` |
| `os` | `time` `clock` `difftime` `date` (with `!` and `*t`) `getenv` (always `nil`) |
| `io` | `write` `read` (`l`, `L`, `n`, `a`) `lines` (with no file name) `stdout` `stderr` `stdin` |

Strings have `string` as their metatable's `__index`, so `s:upper()` works.

Patterns are Lua's own, ported from `lstrlib.c`: classes (`%a %d %s %w %p %c %g %l %u %x`), sets, `%b()`,
`%f[set]`, back references (`%1`) and position captures (`()`). `string.format` knows `%d %i %u %c %x %X %o %a %A %e
%E %f %g %G %q %s %%`, with flags, width and precision.

`print`, `io.write` and `io.stdout:write` write through `Context::setPrintHandler`. `io.stderr:write` writes there as an
error. `io.read` and `io.lines()` read through `Context::setReadLineHandler`. `math.random` is xoshiro128\*\*, and
`math.randomseed(n)` makes it repeat.

## Metatables

All metamethods of Lua 5.4 are consulted except `__gc` and `__mode`: `__index` and `__newindex` (tables or functions,
in chains), `__call`, `__tostring`, `__name`, `__len`, `__eq`, `__lt`, `__le`, `__concat`, `__unm`, the arithmetic and
bitwise ones (`__add` to `__shr`, `__bnot`), `__close`, `__pairs` and `__metatable`.

## Errors

`error` raises any value. A string gets the `chunk:line:` prefix of the caller, as in Lua. Runtime errors use Lua's
words: `attempt to index a nil value (field 'x')`, `attempt to call a nil value (global 'f')`, `attempt to compare
number with string`. `pcall` and `xpcall` catch them, and also catch the errors of host functions and of the engine.
Stack overflow gives `stack overflow` to `pcall`.

An error that leaves the chunk reaches the host as `script::Exception`. Its message names the chunk and the line. A
syntax error is `ErrorCode::SyntaxError`, with Lua's message: `bad.lua:1: unexpected symbol near '@'`.

## The host

1. Set a global with `ctx.global().set(...)`. Lua reads it as a global.
2. Read a Lua global with `ctx.global().get(...)`. A Lua assignment to a global writes the host's global object.
3. Make an instance of a bound class with `Class.new(...)`. Call its methods with `obj:method(...)`.
4. Read a table field with `Value::get("name")`. Read element `t[i]` of a sequence with `Value::get(i - 1)`.
5. Convert a sequence with `ctx.as<std::vector<T>>(v)`.

A host array is a sequence in Lua: `#a`, `a[1]` and `ipairs(a)` work on it. A host function gets its arguments as
given, and its result comes back as one value. The standard library is Lua's own and stays in the context. A Lua
global with the name of a library function (`print`, `string`) does not replace a JavaScript global of that name.

## A Lua-only build

Turn off the other languages to build Lua alone. Pick the engine by size and speed:

| Options | Host app, stripped | `fib(30)` |
| --- | --- | --- |
| (default: the vm core with its compilers) | 4.8 MB | 0.037 s |
| `-DSCRIPT_VM_TIERS=0` (the vm core's interpreter, no compilers) | 3.3 MB | 0.21 s |
| `-DSCRIPT_JS_CORE=dyn` (the old dynamic engine, an interpreter) | 2.1 MB | 0.29 s |

<sub>A host app that runs one chunk, linked with `-Wl,-dead_strip`, Release, arm64 macOS. With no language on the typed
engine, the old dynamic engine has no compiler, so `dyn` is an interpreter too.</sub>

To build the smallest binary:

1. Configure with every other language off and the old engine:

   ```
   cmake -S . -B build-lua -G Ninja -DCMAKE_BUILD_TYPE=Release -DSCRIPT_JS_CORE=dyn \
     -DSCRIPT_LANG_CSHARP=OFF -DSCRIPT_LANG_TYPESCRIPT=OFF -DSCRIPT_LANG_JAVASCRIPT=OFF \
     -DSCRIPT_LANG_PYTHON=OFF -DSCRIPT_LANG_C=OFF -DSCRIPT_LANG_CPP=OFF
   ```

2. Build: `cmake --build build-lua`.
3. Link your program with `libscript.a` and the three libcore archives (`libcore_mem.a`, `libcore_sys.a`,
   `libcore_base.a`).
4. Link with `-Wl,-dead_strip` (macOS) or `-Wl,--gc-sections` (Linux), so the linker drops the code you do not use.
5. Strip the binary.

`SCRIPT_VM_TIERS` has no effect with `dyn`: it sets the vm core's tiers. The two engines run the same Lua, and the
tests run Lua on both.

## How it differs from Lua 5.4

* **Numbers are doubles.** There is no integer subtype. `math.type` says `integer` for a double with no fraction, and
  `3 // 2` is `1`. Integers above 2^53 lose precision. Bitwise operators work on the 64-bit value of a double with no
  fraction.
* **Strings are UTF-16.** `#s`, `s:sub` and `s:byte` count UTF-16 units, not bytes. For ASCII the two are the same.
  `\xNN` escapes that do not make valid UTF-8 give one character for each byte.
* **No coroutines.** The `coroutine` table is there, and each of its functions raises `coroutines are not supported`.
* **No code loading.** `load`, `dofile` and `require` raise an error. The host gives a script what it
  needs through its bindings.
* **No files and no OS.** `io.open` and `io.lines(name)` fail, `os.execute`, `os.remove` and `os.exit` are not there,
  and `os.getenv` gives `nil`.
* **A call that gives no values gives `nil`** where Lua would give nothing: `select('#', f())` is 1 when `f` returns
  nothing. `pcall` and the table constructor follow Lua.
* **`collectgarbage`** does nothing. The heap frees an object when its last reference goes. `count` gives 0.
