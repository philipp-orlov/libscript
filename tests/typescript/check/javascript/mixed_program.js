// @checkJs: true
"use strict";
const EventEmitter = class { constructor() { /** @type {Record<string, Function[]>} */ this.h = {}; } on(n, f) { (this.h[n] = this.h[n] || []).push(f); return this; } emit(n, ...a) { (this.h[n] || []).forEach(f => f(...a)); } };
const em = new EventEmitter(); em.on("x", (a, b) => a + b).emit("x", 1); em.off;
/** @param {string} s @this {{ n: number }} */ function withThis(s) { return this.n + s; } withThis.call({ n: 1 }, "a").zz; withThis.bind({ n: "s" }); withThis.apply({ n: 1 }, [1]);
const util = { inherits(c, p) { c.super_ = p; c.prototype = Object.create(p.prototype); }, /** @type {number | null} */ cur: null, next() { this.cur = 1; return this.cur.zz; } };
util.cur = "s"; util.next().zz; util.added = 1;
async function main() { const r = await fetch("x"); const j = await r.json(); j.a.b; r.nope; for await (const c of r.body) c.zz; const [a, b] = await Promise.all([1, Promise.resolve("s")]); a.zz; b.zz; }
main().then(() => 1).catch(e => e.zz).finally(1);
const m = new Map([["a", 1]]); m.get("a").zz; m.set(1, 1); const s = new Set(); s.add(1); s.zz; const w = new WeakMap(); w.set(1, 1);
const sorted = [3, 1].sort((a, b) => b - a).map(String).filter(Boolean).reduce((acc, x) => { acc[x] = 1; return acc; }, {}); sorted.a;
const re = /a(?<n>b)/.exec("ab"); re.groups.n; re[0].zz; "a".replace(/a/, (m, i) => i); `${em}`.zz; let x = 1, y; y = x; y.zz; [x, y] = [y, "s"]; ({ x, y } = { x: "s", y: 1 });
label: for (;;) { break label; } do { var hoisted = 1; } while (0); hoisted.zz; if (x == "a") { } if (x === "a") { } typeof x === "strin"; x instanceof 1; "q" in 1; void 0 .zz; new.target;
const gen = function* () { const r = yield 1; r.zz; return "s"; }; for (const g of gen()) g.zz; gen().next().value.zz; [...gen()].zz; const { value, done } = gen().next(); if (done) value.zz;
const frozen = Object.freeze({ a: 1 }); frozen.a = 2; const keys = Object.keys(frozen); keys[0].zz; Object.entries({ a: 1 }).map(([k, v]) => v.zz); const cp = { ...frozen, b: 1 }; cp.a.zz; cp.c;
setTimeout(() => { }, "1"); parseInt(1); Math.max("1"); new Date("x").getTime().zz; JSON.stringify({}).zz; isNaN("a"); Number("1").zz; encodeURIComponent({}); Symbol("a").zz; BigInt(1) + 1;
/** @type {any[]} */ const anyArr = []; anyArr[0].x.y; /** @type {unknown} */ const unk = 1; unk.x; /** @type {never} */ const nev = 1;
function dflt(a = {}, b = [], c = null, d = undefined) { a.x; b[0].zz; b.push(1); c.zz; d.zz; } dflt({ x: 1 }, [1], 1, 1);
function destr({ a, b = 1, ...rest } = {}, [c] = []) { a.zz; b.zz; rest.zz; c.zz; } destr({ a: 1 }, [1]); destr();
