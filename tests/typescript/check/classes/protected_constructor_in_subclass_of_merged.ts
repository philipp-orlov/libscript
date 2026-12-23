// @filename: base.ts
class Base { protected constructor() {} }
// @filename: more.ts
interface Base { size: number }
// @filename: derived.ts
class Derived extends Base { copy() { return new Base(); } }
