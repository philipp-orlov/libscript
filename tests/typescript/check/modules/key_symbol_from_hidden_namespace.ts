// @declaration: true
// @filename: type.ts
namespace Keys { export const sym = Symbol(); }
export type Type = { x?: { [Keys.sym]: 0 } };
// @filename: index.ts
import { type Type } from "./type";
export const foo = { ...({} as Type) };
