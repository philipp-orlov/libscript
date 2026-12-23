// @target: es2020
const ok = /a(?<name>b)\k<name>/giu;
const e = /x/gg;
const f = /x/q;
const g = /x/d;
const h = /x/uv;
const i = /(?<n>a)|(?<n>b)/;
const j = /\k<missing>(?<n>a)/;
const k = /(a)\2/;
const l = /[b-a]/;
const m = /a**/;
const n = /(?:a/u;
const o = /\p{Foo}/u;
const p = /\p{L}/;
const q = /a{3,1}/;
