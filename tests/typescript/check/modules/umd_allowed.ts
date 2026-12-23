// @allowUmdGlobalAccess: true
// @filename: umd.d.ts
export = Umd; export as namespace Umd; declare namespace Umd { const v: number; }
// @filename: mod.ts
export {}; Umd.v.foo; Umd.w;
