// @checkJs: true
const a = 1;
a.foo;
b;
undefined.x;
"s" * 2;
if (a === "s") {}
new a();
a();
[1, 2].foreach(x => x);
const { q } = { p: 1 };
for (const x of 1) {}
let c = d;
const d = 1;
function f() { return; 1; }
switch (a) { case "x": } ({ a: 1 }).b;
JSON.prase("{}");
delete a;
const dup = { x: 1, x: 2 };
with (a) {} Promise.resolve(1).then(x => x.foo);
async () => { for await (const z of [1]) z.foo; };
class A extends B {}
class B {} typeof a === "nmber";
