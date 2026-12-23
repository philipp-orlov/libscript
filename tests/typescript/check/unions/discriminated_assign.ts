type Shape =
  | { kind: "circle"; radius: number }
  | { kind: "square"; size: number }
  | { kind: "rect"; w: number; h: number };
const a: Shape = { kind: "circle", radius: 1 };
const b: Shape = { kind: "circle", size: 1 };
const c: Shape = { kind: "square" };
const d: Shape = { kind: "triangle", size: 1 };
const e: Shape = { kind: "rect", w: 1, h: "2" };
const f: Shape = { radius: 1 };
const g: Shape = { kind: "circle", radius: 1, size: 2 };
declare const k: "circle" | "square";
const h: Shape = { kind: k, radius: 1, size: 1 };
const i: Shape = { kind: k, radius: 1 };
function area(s: Shape): number {
  switch (s.kind) {
    case "circle": return s.radius;
    case "square": return s.w;
  }
}
