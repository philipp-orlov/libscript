// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Lua runtime, written in the engine's own JavaScript so that both cores run the same one: the helpers the
// lowered program calls (`__lua.index`, `__lua.add`, `__lua.first`, ...), the global environment `__luaG`, and the
// standard library -- the basic functions, `string` (with Lua's patterns), `table`, `math`, `utf8`, and the parts
// of `os` and `io` a sandbox may have. The natives it starts from (`__lua.write`, `input`, `fixed`,
// `exponential`) are installed by the registration of each core before it runs.
#include "script/internal/lua/prelude.hpp"

namespace script {
namespace internal {
namespace lua {

namespace {

const char* const kPrelude = R"LUA(
(function () {
    'use strict';
    var L = __lua;
    var G = globalThis;
    var ObjectCreate = Object.create, defineProperty = Object.defineProperty, setProto = Object.setPrototypeOf;
    var objectKeys = Object.keys, hasOwnProperty = Object.prototype.hasOwnProperty;
    var isArray = Array.isArray, splice = Array.prototype.splice, arraySort = Array.prototype.sort;
    var isInteger = Number.isInteger, MapCtor = Map, WeakMapCtor = WeakMap, SymbolCtor = Symbol;
    var floor = Math.floor, abs = Math.abs, pow = Math.pow, fromCharCode = String.fromCharCode;
    var BigIntCtor = BigInt, asIntN = BigInt.asIntN, asUintN = BigInt.asUintN, NumberCtor = Number;
    var ErrorCtor = Error, RangeErrorCtor = RangeError, apply = Reflect.apply, DateCtor = Date;
    var write = L.write, input = L.input, toFixedEven = L.fixed, toExponentialEven = L.exponential;
    var hasOwn = function (o, k) { return hasOwnProperty.call(o, k); };

    var MT = SymbolCtor('metatable'), HASH = SymbolCtor('hash');

    // ---- several results ----
    class Multi extends Array {}
    var MP = Multi.prototype;
    var M = function (a) { setProto(a, MP); return a; };
    L.M = M;
    L.ret = function (va) { return va.length === 1 ? va[0] : M(va); };
    var first = function (x) { return x instanceof Multi ? x[0] : x; };
    var mv = function (x) { return x instanceof Multi ? x : [x]; };
    L.first = first;
    L.mv = mv;

    // ---- errors ----
    class LuaError extends ErrorCtor {
        constructor(value, text) { super(text); this.value = value; }
    }
    LuaError.prototype.name = 'LuaError';
    /// "chunk:line: " of the Lua code \`level\` frames up from the runtime, as the reference interpreter's luaL_where.
    var where = function (level) {
        var stack = new ErrorCtor('').stack;
        if (typeof stack !== 'string') return '';
        var lines = stack.split('\n');
        for (var i = 1; i < lines.length; i++) {
            var m = /\((.*):(\d+):\d+\)$/.exec(lines[i]);
            if (!m || m[1] === '<lua>') continue;
            if (--level <= 0) return m[1] + ':' + m[2] + ': ';
        }
        return '';
    };
    var describeError = function (v) {
        if (typeof v === 'string') return v;
        if (typeof v === 'number') return num2str(v);
        if (isArray(v) && metamethod(v, '__tostring') !== undefined) return tostr(v);
        return '(error object is a ' + type(v) + ' value)';
    };
    var raise = function (value) { throw new LuaError(value, describeError(value)); };
    var err = function (message) { raise(where(1) + message); };
    var argError = function (n, fname, message) { err("bad argument #" + n + " to '" + fname + "' (" + message + ")"); };
    var typeError = function (n, fname, expected, v) {
        argError(n, fname, expected + ' expected, got ' + (v === undefined ? 'no value' : type(v)));
    };
    var errorValue = function (e) {
        if (e instanceof LuaError) return e.value;
        if (e instanceof RangeErrorCtor && /call stack/.test(e.message)) return 'stack overflow';
        if (e instanceof ErrorCtor) return e.message;
        return e;
    };

    // ---- types and conversions ----
    var type = function (v) {
        if (v === undefined || v === null) return 'nil';
        switch (typeof v) {
            case 'boolean': return 'boolean';
            case 'number': case 'bigint': return 'number';
            case 'string': return 'string';
            case 'function': return 'function';
        }
        return isArray(v) ? 'table' : 'userdata';
    };
    var truthy = function (v) { return v !== undefined && v !== null && v !== false; };

    var stripZeros = function (s) {
        if (s.indexOf('.') < 0) return s;
        var end = s.length;
        while (s.charCodeAt(end - 1) === 48) end--;
        if (s.charCodeAt(end - 1) === 46) end--;
        return s.slice(0, end);
    };
    var fixExponent = function (s, upper) {
        // "1.5e+7" -> "1.5e+07", as C writes it.
        var at = s.indexOf('e');
        var mant = s.slice(0, at), sign = s[at + 1] === '-' ? '-' : '+', digits = s.slice(at + 2);
        if (digits.length < 2) digits = '0' + digits;
        return mant + (upper ? 'E' : 'e') + sign + digits;
    };
    /// C's %.<p>g (with \`alt\`, %#.<p>g) of a finite number.
    var formatG = function (x, p, alt, upper) {
        if (p === 0) p = 1;
        var sign = x < 0 || (x === 0 && 1 / x < 0) ? '-' : '';
        var a = abs(x);
        if (a === 0) return sign + (alt ? '0.' + '0'.repeat(p - 1) : '0');
        var e = toExponentialEven(a, p - 1);
        var exp = NumberCtor(e.slice(e.indexOf('e') + 1));
        var s;
        if (exp < -4 || exp >= p) {
            var at = e.indexOf('e');
            var mant = e.slice(0, at);
            if (!alt) mant = stripZeros(mant);
            s = fixExponent(mant + e.slice(at), upper);
        } else {
            s = toFixedEven(a, p - 1 - exp);
            if (!alt) s = stripZeros(s);
        }
        return sign + s;
    };
    var num2str = function (x) {
        if (isInteger(x) && x > -9223372036854775808 && x < 9223372036854775808) return '' + x;
        if (x !== x) return 'nan';
        if (x === Infinity) return 'inf';
        if (x === -Infinity) return '-inf';
        return formatG(x, 14, false, false);
    };
    var ids = new WeakMapCtor(), nextId = 0;
    var address = function (v) {
        var id = ids.get(v);
        if (id === undefined) { id = ++nextId; ids.set(v, id); }
        var hex = (0x55550000 + id * 16).toString(16);
        return '0x' + '0'.repeat(14 - hex.length) + hex;
    };
    var tostr = function (v) {
        if (v === undefined || v === null) return 'nil';
        if (v === true) return 'true';
        if (v === false) return 'false';
        if (typeof v === 'number') return num2str(v);
        if (typeof v === 'string') return v;
        if (isArray(v)) {
            var mt = v[MT];
            if (mt !== undefined) {
                var f = mt.__tostring;
                if (f !== undefined && f !== null) {
                    var s = first(call(f, v));
                    if (typeof s !== 'string') err("'__tostring' must return a string");
                    return s;
                }
                if (typeof mt.__name === 'string') return mt.__name + ': ' + address(v);
            }
            return 'table: ' + address(v);
        }
        if (typeof v === 'function') return 'function: ' + address(v);
        if (typeof v === 'bigint') return '' + v;
        return 'userdata: ' + address(v);
    };

    var SPACE = /^[ \f\n\r\t\v]+|[ \f\n\r\t\v]+$/g;
    var DECIMAL = /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/;
    var HEX = /^([+-]?)0[xX]([0-9a-fA-F]*)(?:\.([0-9a-fA-F]*))?(?:[pP]([+-]?\d+))?$/;
    /// A string as a Lua numeral, or undefined.
    var str2num = function (s) {
        s = s.replace(SPACE, '');
        if (DECIMAL.test(s)) return NumberCtor(s);
        var m = HEX.exec(s);
        if (!m || (m[2] === '' && (m[3] === undefined || m[3] === ''))) return undefined;
        var v = 0, i;
        for (i = 0; i < m[2].length; i++) v = v * 16 + parseInt(m[2][i], 16);
        var e = 0;
        if (m[3] !== undefined) for (i = 0; i < m[3].length; i++) { v = v * 16 + parseInt(m[3][i], 16); e -= 4; }
        if (m[4] !== undefined) e += NumberCtor(m[4]);
        // A hexadecimal integer wraps around, as Lua's 64-bit integers do.
        if (m[3] === undefined && m[4] === undefined && v >= 18446744073709551616)
            v = NumberCtor(asIntN(64, BigIntCtor('0x' + m[2])));
        else if (m[3] === undefined && m[4] === undefined && v >= 9223372036854775808)
            v = v - 18446744073709551616;
        v = v * pow(2, e);
        return m[1] === '-' ? -v : v;
    };
    var tonum = function (v) {
        if (typeof v === 'number') return v;
        if (typeof v === 'string') return str2num(v);
        return undefined;
    };

    // ---- tables ----
    var T = function (a) {
        var n = a.length;
        while (n > 0 && a[n - 1] === undefined) n--;
        if (n !== a.length) a.length = n;
        setProto(a, null);
        return a;
    };
    L.T = T;
    var newTable = function () { return setProto([], null); };
    /// A string key that lives in the hash part: an array index ("1") or the array's own "length".
    var hashString = function (k) {
        if (k === 'length') return true;
        var n = k.length;
        if (n === 0 || n > 10) return false;
        for (var i = 0; i < n; i++) {
            var c = k.charCodeAt(i);
            if (c < 48 || c > 57) return false;
        }
        return n === 1 || k.charCodeAt(0) !== 48;
    };
    var hashGet = function (t, k) {
        var h = t[HASH];
        return h === undefined ? undefined : h.get(k);
    };
    var hashSet = function (t, k, v) {
        var h = t[HASH];
        if (v === undefined || v === null) { if (h !== undefined) h.delete(k); return; }
        if (h === undefined) {
            h = new MapCtor();
            defineProperty(t, HASH, { value: h, writable: true, configurable: true });
        }
        h.set(k, v);
    };
    var rawget = function (t, k) {
        if (typeof k === 'number') {
            if (k >= 1 && k <= t.length && isInteger(k)) return t[k - 1];
            return hashGet(t, k);
        }
        if (typeof k === 'string') {
            if (hashString(k)) return hashGet(t, k);
            return hasOwn(t, k) ? t[k] : undefined;
        }
        return hashGet(t, k);
    };
    var rawset = function (t, k, v) {
        if (v === null) v = undefined;
        if (typeof k === 'number') {
            var n = t.length;
            if (k >= 1 && isInteger(k) && k <= n + 1) {
                if (k <= n) {
                    t[k - 1] = v;
                    if (v === undefined && k === n) {
                        while (n > 0 && t[n - 1] === undefined) n--;
                        t.length = n;
                    }
                    return;
                }
                if (v === undefined) return;
                t[n] = v;
                // Keys that were past the end move into the sequence once it reaches them.
                var h = t[HASH];
                if (h !== undefined && h.size !== 0) {
                    var next = n + 2;
                    while (h.has(next)) { t[next - 1] = h.get(next); h.delete(next); next++; }
                }
                return;
            }
            if (k !== k) err('table index is NaN');
            hashSet(t, k, v);
            return;
        }
        if (typeof k === 'string') {
            if (hashString(k)) { hashSet(t, k, v); return; }
            if (v === undefined) delete t[k]; else t[k] = v;
            return;
        }
        if (k === undefined || k === null) err('table index is nil');
        hashSet(t, k, v);
    };
    L.rawset = function (t, k, v) { rawset(t, k, v); };
    var rawlen = function (t) { return t.length; };

    var STRING = newTable();
    var STRING_MT = newTable();
    STRING_MT.__index = STRING;

    var metatableOf = function (v) {
        if (isArray(v)) { var mt = v[MT]; return mt === null ? undefined : mt; }
        if (typeof v === 'string') return STRING_MT;
        return undefined;
    };
    var metamethod = function (v, event) {
        var mt = metatableOf(v);
        if (mt === undefined) return undefined;
        var h = isArray(mt) ? rawget(mt, event) : mt[event];
        return h === null ? undefined : h;
    };

    // Class.new(...) makes an instance of a host class or another engine class, as Lua code expects.
    var constructors = new WeakMap();
    var constructorOf = function (c) {
        var f = constructors.get(c);
        if (f === undefined) {
            f = function (...args) { return new c(...args); };
            constructors.set(c, f);
        }
        return f;
    };
    var index = function (t, k) {
        for (var loop = 0; loop < 2000; loop++) {
            if (isArray(t)) {
                var v = typeof k === 'string' && !hashString(k) ? t[k] : rawget(t, k);
                if (v !== undefined && v !== null) return v;
                var mt = t[MT];
                if (mt === undefined || mt === null) return undefined;
                var h = rawget(mt, '__index');
                if (h === undefined || h === null) return undefined;
                if (typeof h === 'function') return first(h(t, k));
                t = h;
                continue;
            }
            if (typeof t === 'string') {
                t = STRING_MT.__index;
                if (typeof t === 'function') return first(t(t, k));
                continue;
            }
            if (t === undefined || t === null || typeof t === 'boolean' || typeof t === 'number')
                err('attempt to index a ' + type(t) + ' value' + (typeof k === 'string' ? " (field '" + k + "')" : ''));
            var r = t[k];
            if (r === undefined && k === 'new' && typeof t === 'function') return constructorOf(t);
            return r === null ? undefined : r;
        }
        err("'__index' chain too long; possible loop");
    };
    L.index = index;

    var ENV;
    var settable = function (t, k, v) {
        for (var loop = 0; loop < 2000; loop++) {
            if (isArray(t)) {
                var mt = t[MT];
                if (mt !== undefined && mt !== null) {
                    var h = rawget(mt, '__newindex');
                    if (h !== undefined && h !== null && rawget(t, k) === undefined) {
                        if (typeof h === 'function') { h(t, k, v); return; }
                        t = h;
                        continue;
                    }
                }
                rawset(t, k, v);
                return;
            }
            if (t === ENV) { setglobal(k, v); return; }
            if (t === undefined || t === null || typeof t !== 'object' && typeof t !== 'function')
                err('attempt to index a ' + type(t) + ' value' + (typeof k === 'string' ? " (field '" + k + "')" : ''));
            t[k] = v;
            return;
        }
        err("'__newindex' chain too long; possible loop");
    };
    L.settable = settable;
    L.setfield = function (t, k, v) {
        if (isArray(t) && t[MT] === undefined) {
            if (v === undefined || v === null) delete t[k]; else t[k] = v;
            return;
        }
        settable(t, k, v);
    };

    // ---- calls ----
    var callable = function (f, what) {
        if (typeof f === 'function') return f;
        var h = metamethod(f, '__call');
        if (h !== undefined) return function (...args) { return callable(h)(f, ...args); };
        err('attempt to call a ' + type(f) + ' value' + (what ? ' (' + what + ')' : ''));
    };
    L.callable = callable;
    L.iterator = function (f) { return callable(f, 'for iterator'); };
    var call = function (f, ...args) { return callable(f)(...args); };
    var adapters = new WeakMapCtor();
    /// \`obj:m(a)\` on a host object: the host method, called with \`obj\` as its receiver rather than its first argument.
    var hostMethod = function (f) {
        var a = adapters.get(f);
        if (a === undefined) {
            a = function (self, ...args) { return apply(f, self, args); };
            adapters.set(f, a);
        }
        return a;
    };
    L.method = function (o, k) {
        var f;
        if (isArray(o)) {
            f = k === 'length' ? undefined : o[k];
            if (f === undefined || f === null) f = index(o, k);
        } else if (typeof o === 'string') {
            f = index(o, k);
        } else if (o !== null && (typeof o === 'object' || typeof o === 'function')) {
            f = o[k];
            if (typeof f === 'function') return hostMethod(f);
        } else {
            f = index(o, k);
        }
        if (typeof f === 'function') return f;
        return callable(f, "method '" + k + "'");
    };

    // ---- operators ----
    var arithError = function (a, b, x) {
        var bad = x === undefined ? a : b;
        if (typeof bad === 'string') err('attempt to perform arithmetic on a string value');
        err('attempt to perform arithmetic on a ' + type(bad) + ' value');
    };
    var arith = function (a, b, event, op) {
        var x = tonum(a), y = tonum(b);
        if (x !== undefined && y !== undefined) return op(x, y);
        var h = metamethod(a, event);
        if (h === undefined) h = metamethod(b, event);
        if (h !== undefined) return first(call(h, a, b));
        arithError(a, b, x);
    };
    var opAdd = function (x, y) { return x + y; };
    var opSub = function (x, y) { return x - y; };
    var opMul = function (x, y) { return x * y; };
    var opDiv = function (x, y) { return x / y; };
    var opPow = function (x, y) { return pow(x, y); };
    var opMod = function (x, y) {
        if (y === 0 && isInteger(x)) err("attempt to perform 'n%%0'");
        if (y === Infinity) return x >= 0 ? x : (x === -Infinity ? NaN : Infinity);
        if (y === -Infinity) return x <= 0 ? x : -Infinity;
        var m = x % y;
        return m !== 0 && (m < 0) !== (y < 0) ? m + y : m;
    };
    var opIDiv = function (x, y) {
        if (y === 0 && isInteger(x)) err("attempt to perform 'n//0'");
        return floor(x / y);
    };
    L.add = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a + b : arith(a, b, '__add', opAdd); };
    L.sub = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a - b : arith(a, b, '__sub', opSub); };
    L.mul = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a * b : arith(a, b, '__mul', opMul); };
    L.div = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a / b : arith(a, b, '__div', opDiv); };
    L.pow = function (a, b) { return arith(a, b, '__pow', opPow); };
    L.mod = function (a, b) { return arith(a, b, '__mod', opMod); };
    L.idiv = function (a, b) { return arith(a, b, '__idiv', opIDiv); };
    L.neg = function (a) {
        if (typeof a === 'number') return -a;
        var x = tonum(a);
        if (x !== undefined) return -x;
        var h = metamethod(a, '__unm');
        if (h !== undefined) return first(call(h, a, a));
        arithError(a, a, x);
    };

    var toInteger = function (v) {
        var x = tonum(v);
        if (x === undefined) return undefined;
        if (!isInteger(x)) err('number has no integer representation');
        return x;
    };
    var big = function (x) { return asIntN(64, BigIntCtor(x)); };
    var small = function (b) { return NumberCtor(asIntN(64, b)); };
    var bitwise = function (a, b, event, op) {
        var x = typeof a === 'number' || typeof a === 'string' ? toInteger(a) : undefined;
        var y = typeof b === 'number' || typeof b === 'string' ? toInteger(b) : undefined;
        if (x !== undefined && y !== undefined) return op(x, y);
        var h = metamethod(a, event);
        if (h === undefined) h = metamethod(b, event);
        if (h !== undefined) return first(call(h, a, b));
        err('attempt to perform bitwise operation on a ' + type(x === undefined ? a : b) + ' value');
    };
    var isInt32 = function (x) { return typeof x === 'number' && (x | 0) === x; };
    var shiftLeft = function (x, n) {
        if (n <= -64 || n >= 64) return 0;
        if (n < 0) return shiftRight(x, -n);
        if (x >= 0 && x * pow(2, n) < 9007199254740992) return x * pow(2, n);
        return small(asUintN(64, big(x) << BigIntCtor(n)));
    };
    var shiftRight = function (x, n) {
        if (n <= -64 || n >= 64) return 0;
        if (n < 0) return shiftLeft(x, -n);
        if (x >= 0) return floor(x / pow(2, n));
        return small(asUintN(64, big(x)) >> BigIntCtor(n));
    };
    L.band = function (a, b) {
        if (isInt32(a) && isInt32(b)) return a & b;
        return bitwise(a, b, '__band', function (x, y) { return small(big(x) & big(y)); });
    };
    L.bor = function (a, b) {
        if (isInt32(a) && isInt32(b)) return a | b;
        return bitwise(a, b, '__bor', function (x, y) { return small(big(x) | big(y)); });
    };
    L.bxor = function (a, b) {
        if (isInt32(a) && isInt32(b)) return a ^ b;
        return bitwise(a, b, '__bxor', function (x, y) { return small(big(x) ^ big(y)); });
    };
    L.shl = function (a, b) { return bitwise(a, b, '__shl', shiftLeft); };
    L.shr = function (a, b) { return bitwise(a, b, '__shr', shiftRight); };
    L.bnot = function (a) {
        if (isInt32(a)) return ~a;
        return bitwise(a, a, '__bnot', function (x) { return small(~big(x)); });
    };

    var eq = function (a, b) {
        if (a === b) return true;
        if (a === undefined || a === null) return b === undefined || b === null;
        if (!isArray(a) || !isArray(b)) return false;
        var h = metamethod(a, '__eq');
        if (h === undefined) h = metamethod(b, '__eq');
        if (h === undefined) return false;
        return truthy(first(call(h, a, b)));
    };
    L.eq = eq;
    var compareError = function (a, b) {
        var ta = type(a), tb = type(b);
        if (ta === tb) err('attempt to compare two ' + ta + ' values');
        err('attempt to compare ' + ta + ' with ' + tb);
    };
    var lt = function (a, b) {
        var ta = typeof a, tb = typeof b;
        if ((ta === 'number' && tb === 'number') || (ta === 'string' && tb === 'string')) return a < b;
        var h = metamethod(a, '__lt');
        if (h === undefined) h = metamethod(b, '__lt');
        if (h !== undefined) return truthy(first(call(h, a, b)));
        compareError(a, b);
    };
    var le = function (a, b) {
        var ta = typeof a, tb = typeof b;
        if ((ta === 'number' && tb === 'number') || (ta === 'string' && tb === 'string')) return a <= b;
        var h = metamethod(a, '__le');
        if (h === undefined) h = metamethod(b, '__le');
        if (h !== undefined) return truthy(first(call(h, a, b)));
        compareError(a, b);
    };
    L.lt = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a < b : lt(a, b); };
    L.le = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a <= b : le(a, b); };
    L.gt = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a > b : lt(b, a); };
    L.ge = function (a, b) { return typeof a === 'number' && typeof b === 'number' ? a >= b : le(b, a); };

    L.concat = function (a, b) {
        var ta = typeof a, tb = typeof b;
        if (ta === 'string' && tb === 'string') return a + b;
        if ((ta === 'string' || ta === 'number') && (tb === 'string' || tb === 'number'))
            return (ta === 'string' ? a : num2str(a)) + (tb === 'string' ? b : num2str(b));
        var h = metamethod(a, '__concat');
        if (h === undefined) h = metamethod(b, '__concat');
        if (h !== undefined) return first(call(h, a, b));
        var bad = ta === 'string' || ta === 'number' ? b : a;
        err('attempt to concatenate a ' + type(bad) + ' value');
    };
    var len = function (v) {
        if (typeof v === 'string') return v.length;
        var h = metamethod(v, '__len');
        if (h !== undefined) return first(call(h, v));
        if (isArray(v)) return v.length;
        if (v !== null && typeof v === 'object' && typeof v.length === 'number') return v.length;
        err('attempt to get length of a ' + type(v) + ' value');
    };
    L.len = len;

    L.fornum = function (v, what) {
        if (typeof v !== 'number') err("'for' " + what + ' value must be a number');
        if (what === 'step' && v === 0) err("'for' step is zero");
        return v;
    };
    L.checkclose = function (v, name) {
        if (v !== undefined && v !== null && v !== false && metamethod(v, '__close') === undefined)
            err("variable '" + name + "' got a non-closable value");
    };
    L.close = function (v) {
        if (v !== undefined && v !== null && v !== false) call(metamethod(v, '__close'), v, undefined);
    };

    // ---- globals ----
    ENV = ObjectCreate(G);
    var builtinNames = new MapCtor();
    for (var name of Object.getOwnPropertyNames(G)) builtinNames.set(name, true);
    /// A global the host can see: it goes on the engine's global object, unless the name was taken before Lua came
    /// (a JavaScript built-in, a host binding, another language's helper) or is Lua's own library.
    var setglobal = function (k, v) {
        if (v === null) v = undefined;
        if (typeof k !== 'string' || hasOwn(ENV, k) || builtinNames.has(k)) { ENV[k] = v; return; }
        G[k] = v;
    };
    L.setglobal = setglobal;
    var lib = function (target, name, f) {
        defineProperty(f, 'name', { value: name, configurable: true });
        target[name] = f;
    };

    // ---- the basic library ----
    lib(ENV, 'print', function (...args) {
        var out = '';
        for (var i = 0; i < args.length; i++) out += (i ? '\t' : '') + tostr(args[i]);
        write(out + '\n', false);
    });
    lib(ENV, 'type', function (...args) {
        if (args.length === 0) argError(1, 'type', 'value expected');
        return type(args[0]);
    });
    lib(ENV, 'tostring', function (v) { return tostr(v); });
    lib(ENV, 'tonumber', function (v, base) {
        if (base === undefined || base === null) {
            if (typeof v === 'number') return v;
            if (typeof v === 'string') return str2num(v);
            if (arguments.length === 0) argError(1, 'tonumber', 'value expected');
            return undefined;
        }
        var b = toInteger(base);
        if (b === undefined) typeError(2, 'tonumber', 'number', base);
        if (b < 2 || b > 36) argError(2, 'tonumber', 'base out of range');
        if (typeof v !== 'string') typeError(1, 'tonumber', 'string', v);
        var s = v.replace(SPACE, '').toLowerCase();
        var neg = false;
        if (s[0] === '-') { neg = true; s = s.slice(1); }
        if (s.length === 0) return undefined;
        var n = 0;
        for (var i = 0; i < s.length; i++) {
            var c = s.charCodeAt(i);
            var d = c >= 48 && c <= 57 ? c - 48 : c >= 97 && c <= 122 ? c - 87 : 99;
            if (d >= b) return undefined;
            n = n * b + d;
        }
        return neg ? -n : n;
    });
    var checkTable = function (v, n, fname) {
        if (!isArray(v)) typeError(n, fname, 'table', v);
        return v;
    };
    var ipairsResult = M([undefined, undefined]);
    var ipairsNext = function (t, i) {
        i = i + 1;
        var v = isArray(t) && t[MT] === undefined ? (i <= t.length ? t[i - 1] : rawget(t, i)) : index(t, i);
        if (v === undefined || v === null) return undefined;
        ipairsResult[0] = i;
        ipairsResult[1] = v;
        return ipairsResult;
    };
    lib(ENV, 'ipairs', function (t) {
        if (arguments.length === 0) argError(1, 'ipairs', 'table expected, got no value');
        return M([ipairsNext, t, 0]);
    });
    /// The string keys a table holds as properties of its own.
    var fieldKeys = function (t) {
        var all = objectKeys(t), out = [];
        for (var i = 0; i < all.length; i++) if (!hashString(all[i])) out.push(all[i]);
        return out;
    };
    var pairsIterator = function (t) {
        var i = 0, phase = 0, keys = null, at = 0, entries = null, out = M([undefined, undefined]);
        return function () {
            if (phase === 0) {
                while (i < t.length) {
                    var v = t[i++];
                    if (v !== undefined && v !== null) { out[0] = i; out[1] = v; return out; }
                }
                phase = 1;
                keys = isArray(t) ? fieldKeys(t) : objectKeys(t);
            }
            if (phase === 1) {
                while (at < keys.length) {
                    var k = keys[at++], w = t[k];
                    if (w !== undefined && w !== null && (typeof w !== 'function' || hasOwn(t, k))) { out[0] = k; out[1] = w; return out; }
                }
                phase = 2;
                var h = t[HASH];
                entries = h === undefined ? null : h.entries();
            }
            if (entries !== null) {
                for (var r = entries.next(); !r.done; r = entries.next()) {
                    if (r.value[1] !== undefined) { out[0] = r.value[0]; out[1] = r.value[1]; return out; }
                }
                entries = null;
            }
            return undefined;
        };
    };
    var next = function (t, k) {
        checkTable(t, 1, 'next');
        var n = t.length, i, keys, kk;
        var stage = 0;
        if (k === undefined || k === null) {
            i = 0;
        } else if (typeof k === 'number' && isInteger(k) && k >= 1 && k <= n) {
            i = k;
        } else {
            i = n;
            stage = 1;
        }
        for (; i < n; i++) if (t[i] !== undefined) return M([i + 1, t[i]]);
        keys = fieldKeys(t);
        var start = 0;
        if (stage === 1) {
            start = -1;
            if (typeof k === 'string' && !hashString(k)) {
                for (var j = 0; j < keys.length; j++) if (keys[j] === k) { start = j + 1; break; }
                if (start < 0) err("invalid key to 'next'");
            }
        }
        if (start >= 0) {
            for (var j2 = start; j2 < keys.length; j2++) {
                kk = keys[j2];
                if (t[kk] !== undefined) return M([kk, t[kk]]);
            }
        }
        var h = t[HASH];
        if (h === undefined) return undefined;
        var found = start >= 0;
        for (var e of h) {
            if (found) { if (e[1] !== undefined) return M([e[0], e[1]]); continue; }
            if (e[0] === k || (e[0] !== e[0] && k !== k)) found = true;
        }
        if (!found) err("invalid key to 'next'");
        return undefined;
    };
    lib(ENV, 'next', next);
    lib(ENV, 'pairs', function (t) {
        var h = metamethod(t, '__pairs');
        if (h !== undefined) {
            var r = mv(call(h, t));
            return M([r[0], r[1], r[2]]);
        }
        if (isArray(t) || (t !== null && typeof t === 'object')) return M([pairsIterator(t), t, undefined]);
        typeError(1, 'pairs', 'table', t);
    });
    lib(ENV, 'select', function (n, ...args) {
        if (n === '#') return args.length;
        var i = toInteger(n);
        if (i === undefined) typeError(1, 'select', 'number', n);
        if (i < 0) i = args.length + i;
        else if (i === 0) argError(1, 'select', 'index out of range');
        else i = i - 1;
        if (i < 0) argError(1, 'select', 'index out of range');
        return M(args.slice(i));
    });
    lib(ENV, 'rawget', function (t, k) { return rawget(checkTable(t, 1, 'rawget'), k); });
    lib(ENV, 'rawset', function (t, k, v) { rawset(checkTable(t, 1, 'rawset'), k, v); return t; });
    lib(ENV, 'rawequal', function (a, b) { return a === b || ((a === undefined || a === null) && (b === undefined || b === null)); });
    lib(ENV, 'rawlen', function (v) {
        if (isArray(v)) return v.length;
        if (typeof v === 'string') return v.length;
        argError(1, 'rawlen', 'table or string expected');
    });
    lib(ENV, 'setmetatable', function (t, mt) {
        checkTable(t, 1, 'setmetatable');
        if (mt !== undefined && mt !== null && !isArray(mt)) typeError(2, 'setmetatable', 'nil or table', mt);
        var old = t[MT];
        if (old !== undefined && rawget(old, '__metatable') !== undefined) err('cannot change a protected metatable');
        defineProperty(t, MT, { value: mt === null || mt === undefined ? undefined : mt, writable: true, configurable: true });
        return t;
    });
    lib(ENV, 'getmetatable', function (v) {
        var mt = metatableOf(v);
        if (mt === undefined) return undefined;
        var protectedValue = rawget(mt, '__metatable');
        return protectedValue !== undefined ? protectedValue : mt;
    });
    lib(ENV, 'assert', function (...args) {
        if (args.length === 0) argError(1, 'assert', 'value expected');
        if (truthy(args[0])) return args.length === 1 ? args[0] : M(args);
        if (args.length > 1) raise(args[1]);
        raise('assertion failed!');
    });
    var luaError = function (value, level) {
        level = level === undefined || level === null ? 1 : toInteger(level);
        if (typeof value === 'string' && level > 0) value = where(level) + value;
        raise(value);
    };
    lib(ENV, 'error', luaError);
    // error called by pcall itself has no Lua caller, so its message gets no position, as in Lua.
    var protectedCallee = function (f) {
        return f === luaError ? function (value) { raise(value); } : callable(f);
    };
    var results = function (head, r) {
        if (r instanceof Multi) { for (var i = 0; i < r.length; i++) head.push(r[i]); }
        else if (r !== undefined) head.push(r);
        return M(head);
    };
    lib(ENV, 'pcall', function (f, ...args) {
        if (arguments.length === 0) argError(1, 'pcall', 'value expected');
        try {
            return results([true], protectedCallee(f)(...args));
        } catch (e) {
            return M([false, errorValue(e)]);
        }
    });
    lib(ENV, 'xpcall', function (f, handler, ...args) {
        try {
            return results([true], protectedCallee(f)(...args));
        } catch (e) {
            return results([false], call(handler, errorValue(e)));
        }
    });
    lib(ENV, 'collectgarbage', function (opt) {
        if (opt === 'count') return M([0, 0]);
        return 0;
    });
    ENV._G = ENV;
    ENV._VERSION = 'Lua 5.4';
    lib(ENV, 'load', function () { err('load is not available: this Lua compiles no code at run time'); });
    lib(ENV, 'dofile', function () { err('dofile is not available: a script has no file system'); });
    lib(ENV, 'require', function (name) { err("module '" + tostr(name) + "' not found: a script has no file system"); });

    // ---- arguments of library functions ----
    var argString = function (v, n, fname) {
        if (typeof v === 'string') return v;
        if (typeof v === 'number') return num2str(v);
        typeError(n, fname, 'string', v);
    };
    var argInteger = function (v, n, fname) {
        var x = tonum(v);
        if (x === undefined) typeError(n, fname, 'number', v);
        if (!isInteger(x)) argError(n, fname, 'number has no integer representation');
        return x;
    };
    var optInteger = function (v, n, fname, fallback) {
        return v === undefined || v === null ? fallback : argInteger(v, n, fname);
    };
    var argNumber = function (v, n, fname) {
        var x = tonum(v);
        if (x === undefined) typeError(n, fname, 'number', v);
        return x;
    };
    /// A string position: negative counts from the end.
    var startPos = function (pos, length) {
        if (pos > 0) return pos;
        if (pos === 0) return 1;
        if (pos < -length) return 1;
        return length + pos + 1;
    };
    var endPos = function (pos, length) {
        if (pos > length) return length;
        if (pos >= 0) return pos;
        if (pos < -length) return 0;
        return length + pos + 1;
    };

    // ---- patterns: lstrlib.c's matcher ----
    var CAP_UNFINISHED = -1, CAP_POSITION = -2, MAXCCALLS = 200;
    var isalpha = function (c) { return (c >= 65 && c <= 90) || (c >= 97 && c <= 122); };
    var isdigit = function (c) { return c >= 48 && c <= 57; };
    var isspace = function (c) { return c === 32 || (c >= 9 && c <= 13); };
    var iscntrl = function (c) { return c < 32 || c === 127; };
    var ispunct = function (c) { return (c >= 33 && c <= 47) || (c >= 58 && c <= 64) || (c >= 91 && c <= 96) || (c >= 123 && c <= 126); };
    var matchClass = function (c, cl) {
        var res;
        switch (cl | 32) {
            case 97: res = isalpha(c); break;                         // a
            case 99: res = iscntrl(c); break;                         // c
            case 100: res = isdigit(c); break;                        // d
            case 103: res = c >= 33 && c <= 126; break;               // g
            case 108: res = c >= 97 && c <= 122; break;               // l
            case 112: res = ispunct(c); break;                        // p
            case 115: res = isspace(c); break;                        // s
            case 117: res = c >= 65 && c <= 90; break;                // u
            case 119: res = isalpha(c) || isdigit(c); break;          // w
            case 120: res = isdigit(c) || ((c | 32) >= 97 && (c | 32) <= 102); break;  // x
            default: return cl === c;
        }
        if (cl >= 65 && cl <= 90) res = !res;
        return res;
    };
    var classEnd = function (ms, pi) {
        var p = ms.p;
        var c = p.charCodeAt(pi++);
        if (c === 37) {
            if (pi >= ms.plen) err("malformed pattern (ends with '%')");
            return pi + 1;
        }
        if (c === 91) {
            if (p.charCodeAt(pi) === 94) pi++;
            do {
                if (pi >= ms.plen) err("malformed pattern (missing ']')");
                var cc = p.charCodeAt(pi++);
                if (cc === 37 && pi < ms.plen) pi++;
            } while (p.charCodeAt(pi) !== 93);
            return pi + 1;
        }
        return pi;
    };
    var matchBracket = function (ms, c, pi, ec) {
        var p = ms.p, sig = true;
        if (p.charCodeAt(pi + 1) === 94) { sig = false; pi++; }
        while (++pi < ec) {
            var pc = p.charCodeAt(pi);
            if (pc === 37) {
                pi++;
                if (matchClass(c, p.charCodeAt(pi))) return sig;
            } else if (p.charCodeAt(pi + 1) === 45 && pi + 2 < ec) {
                pi += 2;
                if (pc <= c && c <= p.charCodeAt(pi)) return sig;
            } else if (pc === c) {
                return sig;
            }
        }
        return !sig;
    };
    var singleMatch = function (ms, si, pi, ep) {
        if (si >= ms.slen) return false;
        var c = ms.s.charCodeAt(si);
        switch (ms.p.charCodeAt(pi)) {
            case 46: return true;
            case 37: return matchClass(c, ms.p.charCodeAt(pi + 1));
            case 91: return matchBracket(ms, c, pi, ep - 1);
            default: return ms.p.charCodeAt(pi) === c;
        }
    };
    var matchBalance = function (ms, si, pi) {
        if (pi + 1 >= ms.plen) err("malformed pattern (missing arguments to '%b')");
        if (si >= ms.slen || ms.s.charCodeAt(si) !== ms.p.charCodeAt(pi)) return -1;
        var b = ms.p.charCodeAt(pi), e = ms.p.charCodeAt(pi + 1), cont = 1;
        while (++si < ms.slen) {
            var c = ms.s.charCodeAt(si);
            if (c === e) { if (--cont === 0) return si + 1; }
            else if (c === b) cont++;
        }
        return -1;
    };
    var maxExpand = function (ms, si, pi, ep) {
        var i = 0;
        while (singleMatch(ms, si + i, pi, ep)) i++;
        while (i >= 0) {
            var res = doMatch(ms, si + i, ep + 1);
            if (res !== -1) return res;
            i--;
        }
        return -1;
    };
    var minExpand = function (ms, si, pi, ep) {
        for (;;) {
            var res = doMatch(ms, si, ep + 1);
            if (res !== -1) return res;
            if (singleMatch(ms, si, pi, ep)) si++;
            else return -1;
        }
    };
    var startCapture = function (ms, si, pi, what) {
        ms.init[ms.level] = si;
        ms.len[ms.level] = what;
        ms.level++;
        var res = doMatch(ms, si, pi);
        if (res === -1) ms.level--;
        return res;
    };
    var captureToClose = function (ms) {
        for (var level = ms.level - 1; level >= 0; level--) if (ms.len[level] === CAP_UNFINISHED) return level;
        err('invalid pattern capture');
    };
    var endCapture = function (ms, si, pi) {
        var l = captureToClose(ms);
        ms.len[l] = si - ms.init[l];
        var res = doMatch(ms, si, pi);
        if (res === -1) ms.len[l] = CAP_UNFINISHED;
        return res;
    };
    var checkCapture = function (ms, c) {
        var l = c - 49;
        if (l < 0 || l >= ms.level || ms.len[l] === CAP_UNFINISHED) err('invalid capture index %' + (l + 1));
        return l;
    };
    var matchCapture = function (ms, si, c) {
        var l = checkCapture(ms, c);
        var n = ms.len[l];
        if (ms.slen - si >= n && ms.s.substr(ms.init[l], n) === ms.s.substr(si, n)) return si + n;
        return -1;
    };
    var doMatch = function (ms, si, pi) {
        if (++ms.depth > MAXCCALLS) err('pattern too complex');
        var r = matchHere(ms, si, pi);
        ms.depth--;
        return r;
    };
    var matchHere = function (ms, si, pi) {
        var p = ms.p;
        for (;;) {
            if (pi === ms.plen) return si;
            var pc = p.charCodeAt(pi);
            if (pc === 40) {  // (
                if (p.charCodeAt(pi + 1) === 41) return startCapture(ms, si, pi + 2, CAP_POSITION);
                return startCapture(ms, si, pi + 1, CAP_UNFINISHED);
            }
            if (pc === 41) return endCapture(ms, si, pi + 1);  // )
            if (pc === 36 && pi + 1 === ms.plen) return si === ms.slen ? si : -1;  // $ at the end
            if (pc === 37) {  // %
                var nc = p.charCodeAt(pi + 1);
                if (nc === 98) {  // %b
                    si = matchBalance(ms, si, pi + 2);
                    if (si === -1) return -1;
                    pi += 4;
                    continue;
                }
                if (nc === 102) {  // %f
                    pi += 2;
                    if (p.charCodeAt(pi) !== 91) err("missing '[' after '%f' in pattern");
                    var fe = classEnd(ms, pi);
                    var prev = si === 0 ? 0 : ms.s.charCodeAt(si - 1);
                    var cur = si < ms.slen ? ms.s.charCodeAt(si) : 0;
                    if (!matchBracket(ms, prev, pi, fe - 1) && matchBracket(ms, cur, pi, fe - 1)) { pi = fe; continue; }
                    return -1;
                }
                if (nc >= 48 && nc <= 57) {  // %0-9
                    si = matchCapture(ms, si, nc);
                    if (si === -1) return -1;
                    pi += 2;
                    continue;
                }
            }
            var ep = classEnd(ms, pi);
            var epc = p.charCodeAt(ep);
            if (!singleMatch(ms, si, pi, ep)) {
                if (epc === 42 || epc === 63 || epc === 45) { pi = ep + 1; continue; }  // * ? - accept empty
                return -1;
            }
            if (epc === 63) {  // ?
                var res = doMatch(ms, si + 1, ep + 1);
                if (res !== -1) return res;
                pi = ep + 1;
                continue;
            }
            if (epc === 43) return maxExpand(ms, si + 1, pi, ep);  // +
            if (epc === 42) return maxExpand(ms, si, pi, ep);      // *
            if (epc === 45) return minExpand(ms, si, pi, ep);      // -
            si++;
            pi = ep;
        }
    };
    var matchState = function (s, p) {
        return { s: s, slen: s.length, p: p, plen: p.length, level: 0, depth: 0, init: [], len: [] };
    };
    var getCapture = function (ms, i, si, ei) {
        if (i >= ms.level) {
            if (i !== 0) err('invalid capture index %' + (i + 1));
            return ms.s.slice(si, ei);
        }
        var l = ms.len[i];
        if (l === CAP_UNFINISHED) err('unfinished capture');
        if (l === CAP_POSITION) return ms.init[i] + 1;
        return ms.s.substr(ms.init[i], l);
    };
    var captures = function (ms, si, ei, wholeIfNone) {
        var n = ms.level === 0 && wholeIfNone ? 1 : ms.level;
        var out = [];
        for (var i = 0; i < n; i++) out.push(getCapture(ms, i, si, ei));
        return out;
    };
    var SPECIALS = /[\^$*+?.()[\]%-]/;
    var find = function (fname, isFind, s, p, init, plain) {
        s = argString(s, 1, fname);
        p = argString(p, 2, fname);
        var ls = s.length;
        var start = startPos(optInteger(init, 3, fname, 1), ls);
        if (start > ls + 1) return undefined;
        if (isFind && (truthy(plain) || !SPECIALS.test(p))) {
            var at = s.indexOf(p, start - 1);
            return at < 0 ? undefined : M([at + 1, at + p.length]);
        }
        var anchor = p.charCodeAt(0) === 94;
        var ms = matchState(s, p);
        var si = start - 1;
        do {
            ms.level = 0;
            ms.depth = 0;
            var e = doMatch(ms, si, anchor ? 1 : 0);
            if (e !== -1) {
                if (isFind) return M([si + 1, e].concat(captures(ms, -1, 0, false)));
                var caps = captures(ms, si, e, true);
                return caps.length === 1 ? caps[0] : M(caps);
            }
        } while (si++ < ls && !anchor);
        return undefined;
    };
    lib(STRING, 'find', function (s, p, init, plain) { return find('find', true, s, p, init, plain); });
    lib(STRING, 'match', function (s, p, init) { return find('match', false, s, p, init, false); });
    lib(STRING, 'gmatch', function (s, p, init) {
        s = argString(s, 1, 'gmatch');
        p = argString(p, 2, 'gmatch');
        var ls = s.length;
        var si = startPos(optInteger(init, 3, 'gmatch', 1), ls) - 1;
        if (si > ls) si = ls + 1;
        var last = -1;
        var ms = matchState(s, p);
        return function () {
            for (; si <= ls; si++) {
                ms.level = 0;
                ms.depth = 0;
                var e = doMatch(ms, si, 0);
                if (e !== -1 && e !== last) {
                    var from = si;
                    si = last = e;
                    var caps = captures(ms, from, e, true);
                    return caps.length === 1 ? caps[0] : M(caps);
                }
            }
            return undefined;
        };
    });
    lib(STRING, 'gsub', function (s, p, repl, n) {
        s = argString(s, 1, 'gsub');
        p = argString(p, 2, 'gsub');
        var kind = typeof repl;
        if (kind === 'number') { repl = num2str(repl); kind = 'string'; }
        if (kind !== 'string' && kind !== 'function' && !isArray(repl))
            typeError(3, 'gsub', 'string/function/table', repl);
        var max = optInteger(n, 4, 'gsub', s.length + 1);
        var anchor = p.charCodeAt(0) === 94;
        var ms = matchState(s, p);
        var si = 0, last = -1, count = 0, out = '';
        while (count < max) {
            ms.level = 0;
            ms.depth = 0;
            var e = doMatch(ms, si, anchor ? 1 : 0);
            if (e !== -1 && e !== last) {
                count++;
                var whole = s.slice(si, e), value;
                if (kind === 'string') {
                    value = '';
                    for (var i = 0; i < repl.length; i++) {
                        var c = repl[i];
                        if (c !== '%') { value += c; continue; }
                        i++;
                        var d = repl.charCodeAt(i);
                        if (repl[i] === '%') value += '%';
                        else if (d >= 48 && d <= 57) {
                            var cap = d === 48 ? whole : getCapture(ms, d - 49, si, e);
                            value += typeof cap === 'number' ? num2str(cap) : cap;
                        } else err("invalid use of '%' in replacement string");
                    }
                } else {
                    var caps = captures(ms, si, e, true);
                    value = kind === 'function' ? first(repl(...caps)) : index(repl, caps[0]);
                    if (value === undefined || value === null || value === false) value = whole;
                    else if (typeof value === 'number') value = num2str(value);
                    else if (typeof value !== 'string') err('invalid replacement value (a ' + type(value) + ')');
                }
                out += value;
                si = last = e;
            } else if (si < s.length) {
                out += s[si++];
            } else {
                break;
            }
            if (anchor) break;
        }
        return M([out + s.slice(si), count]);
    });

    // ---- the string library ----
    lib(STRING, 'len', function (s) { return argString(s, 1, 'len').length; });
    lib(STRING, 'sub', function (s, i, j) {
        s = argString(s, 1, 'sub');
        var l = s.length;
        var from = startPos(optInteger(i, 2, 'sub', 1), l);
        var to = endPos(optInteger(j, 3, 'sub', -1), l);
        return from > to ? '' : s.slice(from - 1, to);
    });
    lib(STRING, 'upper', function (s) { return argString(s, 1, 'upper').toUpperCase(); });
    lib(STRING, 'lower', function (s) { return argString(s, 1, 'lower').toLowerCase(); });
    lib(STRING, 'rep', function (s, n, sep) {
        s = argString(s, 1, 'rep');
        n = argInteger(n, 2, 'rep');
        if (n <= 0) return '';
        if (sep === undefined || sep === null || sep === '') return s.repeat(n);
        sep = argString(sep, 3, 'rep');
        return (s + sep).repeat(n - 1) + s;
    });
    lib(STRING, 'reverse', function (s) {
        s = argString(s, 1, 'reverse');
        var out = '';
        for (var i = s.length - 1; i >= 0; i--) out += s[i];
        return out;
    });
    lib(STRING, 'byte', function (s, i, j) {
        s = argString(s, 1, 'byte');
        var from = startPos(optInteger(i, 2, 'byte', 1), s.length);
        var to = endPos(optInteger(j, 3, 'byte', from), s.length);
        if (from > to) return undefined;
        var out = [];
        for (var k = from; k <= to; k++) out.push(s.charCodeAt(k - 1));
        return out.length === 1 ? out[0] : M(out);
    });
    lib(STRING, 'char', function (...codes) {
        var out = '';
        for (var i = 0; i < codes.length; i++) {
            var c = argInteger(codes[i], i + 1, 'char');
            if (c < 0 || c > 255) argError(i + 1, 'char', 'value out of range');
            out += fromCharCode(c);
        }
        return out;
    });
    var hexFloat = function (x, upper) {
        var sign = x < 0 || (x === 0 && 1 / x < 0) ? '-' : '';
        x = abs(x);
        var s;
        if (x === 0) s = '0x0p+0';
        else {
            var e = floor(Math.log2(x));
            var m = x / pow(2, e);
            if (m >= 2) { m /= 2; e++; }
            if (m < 1) { m *= 2; e--; }
            var frac = m - 1, digits = '';
            while (frac > 0 && digits.length < 13) {
                frac *= 16;
                var d = floor(frac);
                digits += d.toString(16);
                frac -= d;
            }
            s = '0x1' + (digits ? '.' + digits : '') + 'p' + (e >= 0 ? '+' : '') + e;
        }
        return sign + (upper ? s.toUpperCase() : s);
    };
    var quoteString = function (s) {
        var out = '"';
        for (var i = 0; i < s.length; i++) {
            var c = s.charCodeAt(i), ch = s[i];
            if (ch === '"' || ch === '\\') out += '\\' + ch;
            else if (ch === '\n') out += '\\\n';
            else if (ch === '\r') out += '\\r';
            else if (c === 0) out += isdigit(s.charCodeAt(i + 1)) ? '\\000' : '\\0';
            else if (iscntrl(c)) {
                var code = '' + c;
                if (isdigit(s.charCodeAt(i + 1))) code = '00'.slice(code.length - 1) + code;
                out += '\\' + code;
            } else out += ch;
        }
        return out + '"';
    };
    var pad = function (s, width, left, zero) {
        if (s.length >= width) return s;
        if (left) return s + ' '.repeat(width - s.length);
        if (zero) {
            var signLen = s[0] === '-' || s[0] === '+' || s[0] === ' ' ? 1 : 0;
            if (s.slice(signLen, signLen + 2).toLowerCase() === '0x') signLen += 2;
            return s.slice(0, signLen) + '0'.repeat(width - s.length) + s.slice(signLen);
        }
        return ' '.repeat(width - s.length) + s;
    };
    lib(STRING, 'format', function (fmt, ...args) {
        fmt = argString(fmt, 1, 'format');
        var out = '', arg = 0;
        for (var i = 0; i < fmt.length; i++) {
            var c = fmt[i];
            if (c !== '%') { out += c; continue; }
            i++;
            if (fmt[i] === '%') { out += '%'; continue; }
            var flags = '';
            while (i < fmt.length && '-+ #0'.indexOf(fmt[i]) >= 0) flags += fmt[i++];
            var width = '';
            while (isdigit(fmt.charCodeAt(i))) width += fmt[i++];
            var precision = -1;
            if (fmt[i] === '.') {
                i++;
                var digits = '';
                while (isdigit(fmt.charCodeAt(i))) digits += fmt[i++];
                precision = digits === '' ? 0 : NumberCtor(digits);
            }
            if (width.length > 2 || flags.length > 5) err("invalid conversion '%" + flags + width + "' to 'format'");
            var conv = fmt[i];
            if (conv === undefined) err("invalid conversion '%" + flags + width + "' to 'format'");
            var n = ++arg, v = args[n - 1];
            if (n > args.length && conv !== '%') argError(n + 1, 'format', 'no value');
            var w = width === '' ? 0 : NumberCtor(width);
            var left = flags.indexOf('-') >= 0, zero = flags.indexOf('0') >= 0;
            var plus = flags.indexOf('+') >= 0, space = flags.indexOf(' ') >= 0, alt = flags.indexOf('#') >= 0;
            var signOf = function (neg) { return neg ? '-' : plus ? '+' : space ? ' ' : ''; };
            var s;
            switch (conv) {
                case 'd': case 'i': {
                    var x = argInteger(v, n + 1, 'format');
                    s = '' + abs(x);
                    if (precision >= 0) { while (s.length < precision) s = '0' + s; if (precision === 0 && x === 0) s = ''; }
                    s = signOf(x < 0) + s;
                    out += pad(s, w, left, zero && precision < 0);
                    break;
                }
                case 'u': {
                    var xu = argInteger(v, n + 1, 'format');
                    s = xu < 0 ? asUintN(64, BigIntCtor(xu)).toString() : '' + xu;
                    out += pad(s, w, left, zero);
                    break;
                }
                case 'c': out += pad(fromCharCode(argInteger(v, n + 1, 'format')), w, left, false); break;
                case 'x': case 'X': case 'o': {
                    var xi = argInteger(v, n + 1, 'format');
                    var base = conv === 'o' ? 8 : 16;
                    s = xi < 0 ? asUintN(64, BigIntCtor(xi)).toString(base) : xi.toString(base);
                    if (precision >= 0) while (s.length < precision) s = '0' + s;
                    if (alt && xi !== 0) s = (conv === 'o' ? '0' : '0x') + s;
                    if (conv === 'X') s = s.toUpperCase();
                    out += pad(s, w, left, zero && precision < 0);
                    break;
                }
                case 'a': case 'A': {
                    var xa = argNumber(v, n + 1, 'format');
                    s = hexFloat(xa, conv === 'A');
                    if (s[0] !== '-') s = signOf(false) + s;
                    out += pad(s, w, left, zero);
                    break;
                }
                case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                    var xf = argNumber(v, n + 1, 'format');
                    var p = precision < 0 ? 6 : precision;
                    var neg = xf < 0 || (xf === 0 && 1 / xf < 0);
                    var a = abs(xf);
                    if (a !== a) s = 'nan';
                    else if (a === Infinity) s = 'inf';
                    else if (conv === 'f' || conv === 'F') s = toFixedEven(a, p);
                    else if (conv === 'e' || conv === 'E') s = fixExponent(toExponentialEven(a, p), false);
                    else s = formatG(a, p, alt, false);
                    if (alt && p === 0 && (conv === 'f' || conv === 'F' || conv === 'e' || conv === 'E') && s.indexOf('.') < 0) {
                        var ePos = s.indexOf('e');
                        s = ePos < 0 ? s + '.' : s.slice(0, ePos) + '.' + s.slice(ePos);
                    }
                    if (conv === 'E' || conv === 'G' || conv === 'F') s = s.toUpperCase();
                    s = signOf(neg && a === a) + s;
                    out += pad(s, w, left, zero && a === a && a !== Infinity);
                    break;
                }
                case 'q': {
                    if (typeof v === 'string') s = quoteString(v);
                    else if (typeof v === 'number') {
                        if (isInteger(v)) s = '' + v;
                        else if (v !== v) s = '(0/0)';
                        else if (v === Infinity) s = '1e9999';
                        else if (v === -Infinity) s = '-1e9999';
                        else s = hexFloat(v, false);
                    } else if (v === undefined || v === null || v === true || v === false) s = tostr(v);
                    else argError(n + 1, 'format', 'value has no literal form');
                    out += s;
                    break;
                }
                case 's': {
                    s = tostr(v);
                    if (precision >= 0) s = s.slice(0, precision);
                    out += pad(s, w, left, false);
                    break;
                }
                default:
                    err("invalid conversion '%" + flags + width + (precision >= 0 ? '.' + precision : '') + conv + "' to 'format'");
            }
        }
        return out;
    });
    ENV.string = STRING;

    // ---- the table library ----
    var TABLE = newTable();
    var plain = function (t) { return isArray(t) && t[MT] === undefined; };
    var geti = function (t, i) { return plain(t) ? rawget(t, i) : index(t, i); };
    var seti = function (t, i, v) { if (plain(t)) rawset(t, i, v); else settable(t, i, v); };
    lib(TABLE, 'insert', function (t, ...rest) {
        checkTable(t, 1, 'insert');
        var e = len(t) + 1;
        if (rest.length === 1) { seti(t, e, rest[0]); return; }
        if (rest.length !== 2) err("wrong number of arguments to 'insert'");
        var pos = argInteger(rest[0], 2, 'insert'), v = rest[1];
        if (pos < 1 || pos > e) argError(2, 'insert', 'position out of bounds');
        if (plain(t) && e - 1 === t.length && v !== undefined && v !== null) { splice.call(t, pos - 1, 0, v); return; }
        for (var i = e; i > pos; i--) seti(t, i, geti(t, i - 1));
        seti(t, pos, v);
    });
    lib(TABLE, 'remove', function (t, pos) {
        checkTable(t, 1, 'remove');
        var size = len(t);
        if (pos === undefined) pos = size;
        else {
            pos = argInteger(pos, 2, 'remove');
            if (pos !== size && (pos < 1 || pos > size + 1)) argError(2, 'remove', 'position out of bounds');
        }
        var v = geti(t, pos);
        if (plain(t) && size === t.length && pos >= 1 && pos <= size) {
            splice.call(t, pos - 1, 1);
            var n = t.length;
            while (n > 0 && t[n - 1] === undefined) n--;
            t.length = n;
            return v;
        }
        for (; pos < size; pos++) seti(t, pos, geti(t, pos + 1));
        if (pos <= size) seti(t, pos, undefined);
        return v;
    });
    lib(TABLE, 'concat', function (t, sep, i, j) {
        checkTable(t, 1, 'concat');
        sep = sep === undefined || sep === null ? '' : argString(sep, 2, 'concat');
        var from = optInteger(i, 3, 'concat', 1), to = optInteger(j, 4, 'concat', len(t));
        var parts = [];
        for (var k = from; k <= to; k++) {
            var v = geti(t, k);
            if (typeof v === 'string') parts.push(v);
            else if (typeof v === 'number') parts.push(num2str(v));
            else err("invalid value (at index " + k + ") in table for 'concat'");
        }
        return parts.join(sep);
    });
    lib(TABLE, 'unpack', function (t, i, j) {
        var from = optInteger(i, 2, 'unpack', 1), to = optInteger(j, 3, 'unpack', len(t));
        if (from > to) return M([]);
        if (to - from >= 1e7) err('too many results to unpack');
        var out = [];
        for (var k = from; k <= to; k++) out.push(geti(t, k));
        return out.length === 1 ? out[0] : M(out);
    });
    lib(TABLE, 'pack', function (...args) {
        var n = args.length;
        var t = T(args);
        t.n = n;
        return t;
    });
    lib(TABLE, 'sort', function (t, comp) {
        checkTable(t, 1, 'sort');
        var n = len(t);
        var items = [];
        for (var k = 1; k <= n; k++) items.push(geti(t, k));
        var order;
        if (comp === undefined || comp === null) {
            order = function (a, b) { return lt(a, b) ? -1 : lt(b, a) ? 1 : 0; };
        } else {
            if (typeof comp !== 'function') typeError(2, 'sort', 'function', comp);
            order = function (a, b) { return truthy(first(comp(a, b))) ? -1 : truthy(first(comp(b, a))) ? 1 : 0; };
        }
        arraySort.call(items, order);
        for (var m = 0; m < n; m++) seti(t, m + 1, items[m]);
    });
    lib(TABLE, 'move', function (a1, f, e, t, a2) {
        checkTable(a1, 1, 'move');
        if (a2 === undefined || a2 === null) a2 = a1;
        f = argInteger(f, 2, 'move');
        e = argInteger(e, 3, 'move');
        t = argInteger(t, 4, 'move');
        if (e >= f) {
            var i;
            if (t > e || t <= f || a1 !== a2) for (i = 0; i <= e - f; i++) seti(a2, t + i, geti(a1, f + i));
            else for (i = e - f; i >= 0; i--) seti(a2, t + i, geti(a1, f + i));
        }
        return a2;
    });
    ENV.table = TABLE;

    // ---- the math library ----
    var MATH = newTable();
    var state = [0x9E3779B9 | 0, 0x243F6A88 | 0, 0xB7E15162 | 0, 0x7F4A7C15 | 0];
    var rotl = function (x, k) { return (x << k) | (x >>> (32 - k)); };
    var next32 = function () {
        // xoshiro128**
        var result = Math.imul(rotl(Math.imul(state[1], 5), 7), 9);
        var t = state[1] << 9;
        state[2] ^= state[0];
        state[3] ^= state[1];
        state[1] ^= state[2];
        state[0] ^= state[3];
        state[2] ^= t;
        state[3] = rotl(state[3], 11);
        return result >>> 0;
    };
    var random = function () { return (next32() * 2097152 + (next32() >>> 11)) / 9007199254740992; };
    var seed = function (a, b) {
        state[0] = a | 0;
        state[1] = 0xff;
        state[2] = b | 0;
        state[3] = 0;
        for (var i = 0; i < 16; i++) next32();
    };
    seed((Math.random() * 4294967296) | 0, DateCtor.now() | 0);
    MATH.pi = Math.PI;
    MATH.huge = Infinity;
    MATH.maxinteger = 9223372036854775807;
    MATH.mininteger = -9223372036854775808;
    lib(MATH, 'abs', function (x) { return abs(argNumber(x, 1, 'abs')); });
    lib(MATH, 'ceil', function (x) { return Math.ceil(argNumber(x, 1, 'ceil')); });
    lib(MATH, 'floor', function (x) { return floor(argNumber(x, 1, 'floor')); });
    lib(MATH, 'sqrt', function (x) { return Math.sqrt(argNumber(x, 1, 'sqrt')); });
    lib(MATH, 'exp', function (x) { return Math.exp(argNumber(x, 1, 'exp')); });
    lib(MATH, 'log', function (x, base) {
        x = argNumber(x, 1, 'log');
        if (base === undefined || base === null) return Math.log(x);
        base = argNumber(base, 2, 'log');
        if (base === 2) return Math.log2(x);
        if (base === 10) return Math.log10(x);
        return Math.log(x) / Math.log(base);
    });
    lib(MATH, 'sin', function (x) { return Math.sin(argNumber(x, 1, 'sin')); });
    lib(MATH, 'cos', function (x) { return Math.cos(argNumber(x, 1, 'cos')); });
    lib(MATH, 'tan', function (x) { return Math.tan(argNumber(x, 1, 'tan')); });
    lib(MATH, 'asin', function (x) { return Math.asin(argNumber(x, 1, 'asin')); });
    lib(MATH, 'acos', function (x) { return Math.acos(argNumber(x, 1, 'acos')); });
    lib(MATH, 'atan', function (y, x) {
        y = argNumber(y, 1, 'atan');
        return Math.atan2(y, x === undefined || x === null ? 1 : argNumber(x, 2, 'atan'));
    });
    lib(MATH, 'fmod', function (a, b) {
        a = argNumber(a, 1, 'fmod');
        b = argNumber(b, 2, 'fmod');
        if (b === 0 && isInteger(a) && isInteger(b)) argError(2, 'fmod', 'zero');
        return a % b;
    });
    lib(MATH, 'modf', function (x) {
        x = argNumber(x, 1, 'modf');
        var i = x >= 0 ? floor(x) : Math.ceil(x);
        return M([i, x === Infinity || x === -Infinity ? 0 : x - i]);
    });
    lib(MATH, 'tointeger', function (x) {
        var v = typeof x === 'number' ? x : typeof x === 'string' ? str2num(x) : undefined;
        return v !== undefined && isInteger(v) ? v : undefined;
    });
    lib(MATH, 'type', function (x) {
        if (arguments.length === 0) argError(1, 'type', 'value expected');
        if (typeof x !== 'number') return undefined;
        return isInteger(x) ? 'integer' : 'float';
    });
    lib(MATH, 'ult', function (a, b) {
        return asUintN(64, BigIntCtor(argInteger(a, 1, 'ult'))) < asUintN(64, BigIntCtor(argInteger(b, 2, 'ult')));
    });
    lib(MATH, 'max', function (...args) {
        if (args.length === 0) argError(1, 'max', 'number expected, got no value');
        var best = argNumber(args[0], 1, 'max');
        for (var i = 1; i < args.length; i++) { var v = argNumber(args[i], i + 1, 'max'); if (v > best) best = v; }
        return best;
    });
    lib(MATH, 'min', function (...args) {
        if (args.length === 0) argError(1, 'min', 'number expected, got no value');
        var best = argNumber(args[0], 1, 'min');
        for (var i = 1; i < args.length; i++) { var v = argNumber(args[i], i + 1, 'min'); if (v < best) best = v; }
        return best;
    });
    lib(MATH, 'random', function (m, n) {
        var r = random();
        if (m === undefined) return r;
        var lo, hi;
        if (n === undefined) { lo = 1; hi = argInteger(m, 1, 'random'); if (hi === 0) return floor(r * 9007199254740992) - 4503599627370496; }
        else { lo = argInteger(m, 1, 'random'); hi = argInteger(n, 2, 'random'); }
        if (lo > hi) argError(n === undefined ? 1 : 2, 'random', 'interval is empty');
        return lo + floor(r * (hi - lo + 1));
    });
    lib(MATH, 'randomseed', function (a, b) {
        if (a === undefined) seed((Math.random() * 4294967296) | 0, DateCtor.now() | 0);
        else seed(argNumber(a, 1, 'randomseed'), b === undefined ? 0 : argNumber(b, 2, 'randomseed'));
    });
    ENV.math = MATH;

    // ---- utf8 (over the characters of the engine's strings) ----
    var UTF8 = newTable();
    UTF8.charpattern = '[\0-\x7F\xC2-\xFD][\x80-\xBF]*';
    lib(UTF8, 'char', function (...codes) {
        var out = '';
        for (var i = 0; i < codes.length; i++) out += String.fromCodePoint(argInteger(codes[i], i + 1, 'char'));
        return out;
    });
    lib(UTF8, 'len', function (s, i, j) {
        s = argString(s, 1, 'len');
        var from = startPos(optInteger(i, 2, 'len', 1), s.length), to = endPos(optInteger(j, 3, 'len', -1), s.length);
        var n = 0;
        for (var k = from - 1; k < to; k++) {
            var c = s.charCodeAt(k);
            if (c >= 0xD800 && c <= 0xDBFF) k++;
            n++;
        }
        return n;
    });
    lib(UTF8, 'codepoint', function (s, i, j) {
        s = argString(s, 1, 'codepoint');
        var from = startPos(optInteger(i, 2, 'codepoint', 1), s.length);
        var to = endPos(optInteger(j, 3, 'codepoint', from), s.length);
        var out = [];
        for (var k = from - 1; k < to; k++) {
            var c = s.codePointAt(k);
            out.push(c);
            if (c > 0xFFFF) k++;
        }
        return out.length === 1 ? out[0] : M(out);
    });
    lib(UTF8, 'codes', function (s) {
        s = argString(s, 1, 'codes');
        var result = M([undefined, undefined]);
        return M([function (str, i) {
            i = i > 0 ? i + (s.codePointAt(i - 1) > 0xFFFF ? 2 : 1) : 1;
            if (i > s.length) return undefined;
            result[0] = i;
            result[1] = s.codePointAt(i - 1);
            return result;
        }, s, 0]);
    });
    ENV.utf8 = UTF8;

    // ---- os and io: what a sandbox may have ----
    var OS = newTable();
    var started = DateCtor.now();
    lib(OS, 'time', function (t) {
        if (t === undefined || t === null) return floor(DateCtor.now() / 1000);
        checkTable(t, 1, 'time');
        var field = function (k, fallback) {
            var v = index(t, k);
            if (v === undefined || v === null) {
                if (fallback === undefined) err("field '" + k + "' missing in date table");
                return fallback;
            }
            return argInteger(v, 1, 'time');
        };
        var d = new DateCtor(field('year'), field('month') - 1, field('day'), field('hour', 12), field('min', 0), field('sec', 0));
        return floor(d.getTime() / 1000);
    });
    lib(OS, 'clock', function () { return (DateCtor.now() - started) / 1000; });
    lib(OS, 'difftime', function (a, b) { return argNumber(a, 1, 'difftime') - (b === undefined ? 0 : argNumber(b, 2, 'difftime')); });
    var DAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
    var MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
    var two = function (n) { return n < 10 ? '0' + n : '' + n; };
    lib(OS, 'date', function (format, time) {
        format = format === undefined || format === null ? '%c' : argString(format, 1, 'date');
        var d = new DateCtor(time === undefined || time === null ? DateCtor.now() : argNumber(time, 2, 'date') * 1000);
        var utc = format[0] === '!';
        if (utc) format = format.slice(1);
        var Y = utc ? d.getUTCFullYear() : d.getFullYear(), m = utc ? d.getUTCMonth() : d.getMonth();
        var D = utc ? d.getUTCDate() : d.getDate(), H = utc ? d.getUTCHours() : d.getHours();
        var Mi = utc ? d.getUTCMinutes() : d.getMinutes(), S = utc ? d.getUTCSeconds() : d.getSeconds();
        var W = utc ? d.getUTCDay() : d.getDay();
        var yday = floor((DateCtor.UTC(Y, m, D) - DateCtor.UTC(Y, 0, 1)) / 86400000) + 1;
        if (format.slice(0, 2) === '*t') {
            var t = newTable();
            t.year = Y; t.month = m + 1; t.day = D; t.hour = H; t.min = Mi; t.sec = S;
            t.wday = W + 1; t.yday = yday; t.isdst = false;
            return t;
        }
        var out = '';
        for (var i = 0; i < format.length; i++) {
            if (format[i] !== '%') { out += format[i]; continue; }
            var c = format[++i];
            switch (c) {
                case 'Y': out += Y; break;
                case 'y': out += two(Y % 100); break;
                case 'm': out += two(m + 1); break;
                case 'd': out += two(D); break;
                case 'H': out += two(H); break;
                case 'I': out += two(H % 12 === 0 ? 12 : H % 12); break;
                case 'M': out += two(Mi); break;
                case 'S': out += two(S); break;
                case 'p': out += H < 12 ? 'AM' : 'PM'; break;
                case 'A': out += DAYS[W]; break;
                case 'a': out += DAYS[W].slice(0, 3); break;
                case 'B': out += MONTHS[m]; break;
                case 'b': out += MONTHS[m].slice(0, 3); break;
                case 'j': out += ('00' + yday).slice(-3); break;
                case 'w': out += W; break;
                case 'x': out += two(m + 1) + '/' + two(D) + '/' + two(Y % 100); break;
                case 'X': out += two(H) + ':' + two(Mi) + ':' + two(S); break;
                case 'c': out += DAYS[W].slice(0, 3) + ' ' + MONTHS[m].slice(0, 3) + ' ' + (D < 10 ? ' ' + D : D) + ' ' + two(H) + ':' + two(Mi) + ':' + two(S) + ' ' + Y; break;
                case '%': out += '%'; break;
                default: err("bad argument #1 to 'date' (invalid conversion specifier '%" + (c === undefined ? '' : c) + "')");
            }
        }
        return out;
    });
    lib(OS, 'getenv', function () { return undefined; });
    ENV.os = OS;

    var IO = newTable();
    var writer = function (isError) {
        var file = newTable();
        lib(file, 'write', function (self, ...args) {
            var out = '';
            for (var i = 0; i < args.length; i++) {
                var v = args[i];
                if (typeof v === 'string') out += v;
                else if (typeof v === 'number') out += num2str(v);
                else typeError(i + 1, 'write', 'string', v);
            }
            write(out, isError);
            return self;
        });
        lib(file, 'flush', function (self) { return self; });
        lib(file, 'close', function () { return true; });
        lib(file, 'setvbuf', function () { return true; });
        return file;
    };
    var readLine = function () { var line = input(); return line === null ? undefined : line; };
    var read = function (format) {
        if (format === undefined || format === null) format = 'l';
        if (typeof format === 'number') { var l = readLine(); return l === undefined ? undefined : l.slice(0, format); }
        format = argString(format, 1, 'read').replace(/^\*/, '');
        switch (format[0]) {
            case 'l': return readLine();
            case 'L': { var line = readLine(); return line === undefined ? undefined : line + '\n'; }
            case 'n': { var t = readLine(); return t === undefined ? undefined : str2num(t); }
            case 'a': {
                var all = '', next;
                while ((next = readLine()) !== undefined) all += next + '\n';
                return all;
            }
        }
        argError(1, 'read', 'invalid format');
    };
    IO.stdout = writer(false);
    IO.stderr = writer(true);
    IO.stdin = newTable();
    lib(IO.stdin, 'read', function (self, ...formats) { return formats.length > 1 ? M(formats.map(read)) : read(formats[0]); });
    lib(IO.stdin, 'lines', function () { return readLine; });
    lib(IO.stdin, 'close', function () { return true; });
    lib(IO, 'write', function (...args) { return IO.stdout.write(IO.stdout, ...args); });
    lib(IO, 'read', function (...formats) { return formats.length > 1 ? M(formats.map(read)) : read(formats[0]); });
    lib(IO, 'lines', function (name) {
        if (name !== undefined && name !== null) err('io.lines: a script has no file system');
        return readLine;
    });
    lib(IO, 'open', function (name) { return M([undefined, tostr(name) + ': a script has no file system', 2]); });
    ENV.io = IO;

    var COROUTINE = newTable();
    var noCoroutines = function () { err('coroutines are not supported'); };
    for (var cname of ['create', 'resume', 'yield', 'status', 'wrap', 'isyieldable', 'running', 'close'])
        lib(COROUTINE, cname, noCoroutines);
    ENV.coroutine = COROUTINE;

    defineProperty(G, '__luaG', { value: ENV, writable: false, enumerable: false, configurable: false });
})();
)LUA";

}  // namespace

const char* prelude() noexcept
{
    return kPrelude;
}

}  // namespace lua
}  // namespace internal
}  // namespace script
