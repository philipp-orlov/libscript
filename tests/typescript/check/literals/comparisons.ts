const a = 1, b = 2;
if (a === b) {}
let s: "x" | "y" = "x";
if (s === "z") {}
declare let t: "x" | "y";
if (t === "z") {}
if (t !== "x" && t !== "y") { t.length; }
switch (t) { case "x": break; case "w": break; }
const o = { k: 1 as 1 };
if (o.k == 2) {}
if (1 as number === "1") {}
if ({} === {}) {}
if ([] == []) {}
if (NaN === 1) {}
if (a !== NaN) {}
declare let u: string | undefined;
if (u === null) {}
if (u === 1) {}
if (typeof u === "strnig") {}
