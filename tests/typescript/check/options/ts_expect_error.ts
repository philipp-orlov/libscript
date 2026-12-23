const a: number = "s"; // same line
// @ts-expect-error
const b: number = "s";
// @ts-expect-error because
const c: number = 1;
// @ts-ignore
const d: number = "s";
/* @ts-ignore */
const e: number = "s";
/* @ts-expect-error */
const f: number = 1;
// @ts-expect-error

const g: number = "s";
//@ts-expect-error
const h: number =
  "s";
const i = {
  // @ts-expect-error
  a: undefinedName,
  b: undefinedName2,
};
// @ts-ignore @ts-expect-error
const j: number = "s"; const k: number = "s";
/// @ts-ignore
const l: number = "s";
