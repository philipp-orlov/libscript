// Micro cases with calibrated timing: each case runs until it takes 40 ms, then the best of four runs is kept.
// Prints "name ns-per-operation". Runs on libscript, node and bun alike. bench/micro/run.sh compares two binaries.
var print = globalThis.print || console.log;
var now = (typeof performance !== 'undefined' && performance.now) ? function(){ return performance.now(); } : Date.now;
var sink = 0;
function bench(name, f, per) {
  // f(n) runs n operations. Calibrate to ~150 ms, three rounds, best.
  var n = 1000; f(n); f(n);
  for (;;) { var t0 = now(); f(n); var dt = now() - t0; if (dt >= 40) break; n *= 4; }
  var best = 1e30;
  for (var r = 0; r < 4; r++) { var t0 = now(); f(n); var dt = now() - t0; if (dt < best) best = dt; }
  print(name + ' ' + (best * 1e6 / n / (per || 1)).toFixed(2));
}
// ---- objects and calls
function P(x, y) { this.x = x; this.y = y; }
P.prototype.sum = function() { return this.x + this.y; };
class V { constructor(x, y) { this.x = x; this.y = y; } add(o) { return new V(this.x + o.x, this.y + o.y); } get len() { return this.x + this.y; } }
bench('obj_literal', function(n) { var s = 0; for (var i = 0; i < n; i++) { var p = { x: i, y: 2 }; s += p.y; } sink += s; });
bench('new_P_method', function(n) { var s = 0; for (var i = 0; i < n; i++) { var p = new P(i, 2); s += p.sum(); } sink += s; });
bench('class_add', function(n) { var a = new V(1, 2), b = new V(3, 4); for (var i = 0; i < n; i++) a = a.add(b); sink += a.x; });
class V3 extends V { constructor(x, y, z) { super(x, y); this.z = z; } }
bench('new_derived', function(n) { var s = 0; for (var i = 0; i < n; i++) { var v = new V3(i, 2, 3); s += v.x + v.z; } sink += s; });
bench('getter', function(n) { var a = new V(1, 2), s = 0; for (var i = 0; i < n; i++) s += a.len; sink += s; });
class SV { constructor() { this._v = 0; } set v(x) { this._v = x; } }
bench('setter', function(n) { var a = new SV(); for (var i = 0; i < n; i++) a.v = i; sink += a._v; });
function mk(k) { return function() { return k; }; }
bench('closure_make_call', function(n) { var s = 0; for (var i = 0; i < n; i++) s += mk(i)(); sink += s; });
function add3(a, b, c) { return a + b + c; }
bench('call_apply', function(n) { var s = 0, a = [1, 2, 3]; for (var i = 0; i < n; i++) s += add3.apply(null, a); sink += s; });
var ow = { wrap: function () { return add3.apply(this, arguments); } };
bench('apply_arguments', function(n) { var s = 0; for (var i = 0; i < n; i++) s += ow.wrap(i, 2, 3); sink += s; });
bench('call_call', function(n) { var s = 0; for (var i = 0; i < n; i++) s += add3.call(null, i, 2, 3); sink += s; });
bench('call_spread', function(n) { var s = 0, a = [1, 2, 3]; for (var i = 0; i < n; i++) s += add3(...a); sink += s; });
var bound = add3.bind(null, 1);
bench('call_bound', function(n) { var s = 0; for (var i = 0; i < n; i++) s += bound(i, 3); sink += s; });
function rest() { var s = 0; for (var i = 0; i < arguments.length; i++) s += arguments[i]; return s; }
bench('arguments', function(n) { var s = 0; for (var i = 0; i < n; i++) s += rest(i, 2, 3); sink += s; });
function rest2(...a) { return a.length + a[0]; }
bench('rest_params', function(n) { var s = 0; for (var i = 0; i < n; i++) s += rest2(i, 2, 3); sink += s; });
bench('destructure_obj', function(n) { var s = 0, o = { a: 1, b: 2, c: 3 }; for (var i = 0; i < n; i++) { var { a, b, c } = o; s += a + b + c; } sink += s; });
bench('destructure_arr', function(n) { var s = 0, o = [1, 2, 3]; for (var i = 0; i < n; i++) { var [a, b, c] = o; s += a + b + c; } sink += s; });
bench('obj_spread', function(n) { var s = 0, o = { a: 1, b: 2, c: 3 }; for (var i = 0; i < n; i++) { var q = { ...o, d: i }; s += q.d; } sink += s; });
bench('try_catch_throw', function(n) { var s = 0; for (var i = 0; i < n; i++) { try { throw new Error('x'); } catch (e) { s++; } } sink += s; });
bench('instanceof', function(n) { var s = 0, a = new V(1, 2); for (var i = 0; i < n; i++) if (a instanceof V) s++; sink += s; });
bench('typeof_switch', function(n) { var s = 0, v = [1, 'a', {}, null, undefined, true]; for (var i = 0; i < n; i++) { switch (typeof v[i % 6]) { case 'number': s += 1; break; case 'string': s += 2; break; case 'object': s += 3; break; default: s += 4; } } sink += s; });
// ---- arrays
var arr = []; for (var i = 0; i < 1000; i++) arr.push(i);
var darr = arr.map(function(x) { return x + 0.5; });
var oarr = arr.map(function(x) { return { k: x, name: 'n' + x }; });
bench('arr_for_sum', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var i = 0; i < arr.length; i++) s += arr[i]; sink += s; });
bench('arr_forof_sum', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var x of arr) s += x; sink += s; });
bench('arr_forEach', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) arr.forEach(function(x) { s += x; }); sink += s; });
bench('arr_map', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.map(function(x) { return x * 2; }).length; sink += s; });
bench('arr_filter', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.filter(function(x) { return x & 1; }).length; sink += s; });
bench('arr_reduce', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.reduce(function(a, x) { return a + x; }, 0); sink += s; });
bench('arr_indexOf', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.indexOf(999); sink += s; });
bench('arr_includes_dbl', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += darr.includes(999.5) ? 1 : 0; sink += s; });
bench('arr_slice', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.slice(10, 990).length; sink += s; });
bench('arr_concat', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.concat(arr).length; sink += s; }, 2);
bench('arr_spread_copy', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += [...arr].length; sink += s; });
bench('arr_push_pop', function(n) { var a = []; for (var i = 0; i < n; i++) { a.push(i); a.push(i); a.pop(); a.pop(); } sink += a.length; });
bench('arr_shift_queue', function(n) { var a = []; for (var i = 0; i < 64; i++) a.push(i); for (var i = 0; i < n; i++) { a.push(i); sink += a.shift(); } });
bench('arr_sort_int', function(n) { for (var k = 0; k < n; k += 1000) { var a = arr.slice(); a.reverse(); a.sort(function(x, y) { return x - y; }); sink += a[0]; } });
bench('arr_join', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += arr.join(',').length; sink += s; });
bench('arr_find_obj', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) s += oarr.find(function(o) { return o.k === 999; }).k; sink += s; });
var f64 = new Float64Array(1000); for (var i = 0; i < 1000; i++) f64[i] = i * 0.5;
bench('f64_sum', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var i = 0; i < f64.length; i++) s += f64[i]; sink += s; });
bench('f64_axpy', function(n) { var y = new Float64Array(1000); for (var k = 0; k < n; k += 1000) for (var i = 0; i < 1000; i++) y[i] = y[i] + 1.5 * f64[i]; sink += y[5]; });
// ---- maps
var m = new Map(), st = new Set(), om = {};
for (var i = 0; i < 1000; i++) { m.set('k' + i, i); st.add(i); om['k' + i] = i; }
var keys = Object.keys(om);
bench('map_get_str', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var i = 0; i < 1000; i++) s += m.get(keys[i]); sink += s; });
bench('set_has_int', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var i = 0; i < 1000; i++) if (st.has(i)) s++; sink += s; });
bench('map_set_delete', function(n) { var q = new Map(); for (var i = 0; i < n; i++) { q.set(i, i); q.delete(i - 8); } sink += q.size; });
bench('obj_dyn_key_get', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var i = 0; i < 1000; i++) s += om[keys[i]]; sink += s; });
bench('obj_keys', function(n) { var s = 0, o = { a: 1, b: 2, c: 3, d: 4 }; for (var i = 0; i < n; i++) s += Object.keys(o).length; sink += s; });
bench('for_in', function(n) { var s = 0, o = { a: 1, b: 2, c: 3, d: 4 }; for (var i = 0; i < n; i++) for (var k in o) s += o[k]; sink += s; }, 4);
bench('map_forof', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var [a, b] of m) s += b; sink += s; });
// ---- strings
var text = ''; for (var i = 0; i < 200; i++) text += 'The quick brown fox jumps over the lazy dog, ' + i + '; ';
var words = text.split(' ');
bench('str_concat_num', function(n) { var s = ''; for (var i = 0; i < n; i++) { s += i; if (s.length > 4096) s = ''; } sink += s.length; });
bench('str_template', function(n) { var s = 0; for (var i = 0; i < n; i++) s += `id=${i}&name=${'x'}&v=${i + 1}`.length; sink += s; });
bench('str_charCodeAt', function(n) { var s = 0; for (var k = 0; k < n; k += text.length) for (var i = 0; i < text.length; i++) s += text.charCodeAt(i); sink += s; });
bench('str_index_char', function(n) { var s = 0; for (var k = 0; k < n; k += text.length) for (var i = 0; i < text.length; i++) if (text[i] === 'o') s++; sink += s; });
bench('str_indexOf', function(n) { var s = 0; for (var i = 0; i < n; i++) s += text.indexOf('dog, 199'); sink += s; });
bench('str_split', function(n) { var s = 0; for (var k = 0; k < n; k += words.length) s += text.split(' ').length; sink += s; });
bench('str_slice', function(n) { var s = 0; for (var i = 0; i < n; i++) s += text.slice(i & 255, (i & 255) + 40).length; sink += s; });
bench('str_substring_cmp', function(n) { var s = 0; for (var i = 0; i < n; i++) if (text.substring(4, 9) === 'quick') s++; sink += s; });
bench('str_replace_re', function(n) { var s = 0; for (var i = 0; i < n; i += 100) s += text.replace(/o/g, '0').length; sink += s; }, 1);
bench('str_toLowerCase', function(n) { var s = 0; for (var i = 0; i < n; i += 100) s += text.toLowerCase().length; sink += s; });
bench('str_startsWith', function(n) { var s = 0; for (var i = 0; i < n; i++) if (words[i % 64].startsWith('qu')) s++; sink += s; });
bench('str_eq_words', function(n) { var s = 0; for (var i = 0; i < n; i++) if (words[i % 512] === 'lazy') s++; sink += s; });
bench('str_trim', function(n) { var s = 0, w = '   some header value  '; for (var i = 0; i < n; i++) s += w.trim().length; sink += s; });
bench('str_fromCharCode', function(n) { var s = 0; for (var i = 0; i < n; i++) s += String.fromCharCode(65 + (i & 15)).length; sink += s; });
bench('num_toString', function(n) { var s = 0; for (var i = 0; i < n; i++) s += (i * 7919 % 100003).toString().length; sink += s; });
bench('dbl_toString', function(n) { var s = 0; for (var i = 0; i < n; i++) s += (i * 0.37).toString().length; sink += s; });
bench('parseInt', function(n) { var s = 0, w = ['12', '345', '6789', '10']; for (var i = 0; i < n; i++) s += parseInt(w[i & 3], 10); sink += s; });
bench('parseFloat', function(n) { var s = 0, w = ['12.5', '345.25', '6789.125', '1e3']; for (var i = 0; i < n; i++) s += parseFloat(w[i & 3]); sink += s; });
// ---- regexp
var reDate = /(\d{4})-(\d{2})-(\d{2})/, reWord = /\b[a-z]+\b/g;
bench('re_test', function(n) { var s = 0; for (var i = 0; i < n; i++) if (reDate.test('on 2026-12-07 at noon')) s++; sink += s; });
bench('re_exec_groups', function(n) { var s = 0; for (var i = 0; i < n; i++) s += reDate.exec('on 2026-12-07 at noon')[2].length; sink += s; });
bench('re_match_all_g', function(n) { var s = 0; for (var i = 0; i < n; i += 1800) s += text.match(reWord).length; sink += s; });
// ---- JSON
var jobj = { id: 12345, name: 'Some Name', tags: ['a', 'b', 'c'], nested: { ok: true, v: 1.5, list: [1, 2, 3, 4, 5, 6, 7, 8] }, text: 'hello world, this is a moderately long string value' };
var jlist = []; for (var i = 0; i < 100; i++) jlist.push(jobj);
var jtext = JSON.stringify(jlist);
bench('json_stringify_per_KB', function(n) { var s = 0; for (var i = 0; i < n; i += 1000) s += JSON.stringify(jlist).length; sink += s; }, jtext.length / 1024 / 1000);
bench('json_parse_per_KB', function(n) { var s = 0; for (var i = 0; i < n; i += 1000) s += JSON.parse(jtext).length; sink += s; }, jtext.length / 1024 / 1000);
bench('json_small_roundtrip', function(n) { var s = 0; for (var i = 0; i < n; i++) s += JSON.parse(JSON.stringify(jobj)).id; sink += s; });
// ---- generators, iterators, promises
function* gen(k) { for (var i = 0; i < k; i++) yield i; }
bench('generator_yield', function(n) { var s = 0; for (var x of gen(n)) s += x; sink += s; });
bench('generator_make', function(n) { var s = 0; for (var i = 0; i < n; i++) for (var x of gen(2)) s += x; sink += s; });
bench('entries_destructure', function(n) { var s = 0; for (var k = 0; k < n; k += 1000) for (var [i, v] of arr.entries()) s += v; sink += s; });
bench('native_identity', function(n) { var s = 0, f = Math.abs; for (var i = 0; i < n; i++) s += f(i); sink += s; });
bench('native_isInteger', function(n) { var s = 0; for (var i = 0; i < n; i++) s += Number.isInteger(i * 0.5) ? 1 : 0; sink += s; });
bench('math_mix', function(n) { var s = 0; for (var i = 0; i < n; i++) s += Math.sqrt(i) + Math.floor(i / 3) + Math.abs(i - 5) + Math.imul(i, 3); sink += s; });
bench('math_sin_exp', function(n) { var s = 0; for (var i = 0; i < n; i++) s += Math.sin(i * 0.001) + Math.exp(-i * 1e-7); sink += s; });
bench('bigint_add', function(n) { var s = 0n; for (var i = 0; i < n; i++) s += 3n; sink += Number(s & 1n); });
bench('date_now', function(n) { var s = 0; for (var i = 0; i < n; i++) s += Date.now() & 1; sink += s; });
bench('new_date_iso', function(n) { var s = 0; for (var i = 0; i < n; i++) s += new Date(1700000000000 + i).toISOString().length; sink += s; });
// async last: timings need the job queue
var asyncDone = false;
async function leaf(x) { return x + 1; }
async function chain(n) { var s = 0; for (var i = 0; i < n; i++) s += await leaf(i); return s; }
async function awaitValue(n) { var s = 0; for (var i = 0; i < n; i++) s += await i; return s; }
function promiseThen(n) { var p = Promise.resolve(0); for (var i = 0; i < n; i++) p = p.then(function(v) { return v + 1; }); return p; }
(async function() {
  var tests = [['async_await_call', chain], ['await_value', awaitValue], ['promise_then_chain', promiseThen]];
  for (var t = 0; t < tests.length; t++) {
    var f = tests[t][1], n = 200000; await f(20000); await f(20000);
    var best = 1e30;
    for (var r = 0; r < 4; r++) { var t0 = now(); await f(n); var dt = now() - t0; if (dt < best) best = dt; }
    print(tests[t][0] + ' ' + (best * 1e6 / n).toFixed(2));
  }
  if (sink === 0.5) print(sink);
})();
