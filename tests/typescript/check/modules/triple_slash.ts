// @filename: defs.d.ts
declare const fromDefs: number;
// @filename: node_modules/@types/tt/index.d.ts
declare const fromTypes: string;
// @filename: main.ts
/// <reference path="./defs.d.ts" />
/// <reference path="./missing.d.ts" />
/// <reference path="./main.ts" />
/// <reference types="tt" />
/// <reference types="nope" />
/// <reference lib="es2099" />
/// <reference lib="dom.iterable" />
fromDefs.foo;
fromTypes.foo;
