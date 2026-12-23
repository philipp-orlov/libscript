enum Color { Red, Green = "g", Blue = 5 }
let c = Color.Red;
c = Color.Green;
c = 0;
c = 5;
c = 7;
c = "g";
const d: Color.Red = Color.Blue;
const e: Color.Green = "g";
const n: number = Color.Red;
const s: string = Color.Green;
const m: number = Color.Green;
let lit: `a-${number}` = "a-1";
lit = "a-b";
lit = `a-${1 + 1}`;
const x = `a-${1}` as const;
lit = x;
declare let str: string;
lit = str;
