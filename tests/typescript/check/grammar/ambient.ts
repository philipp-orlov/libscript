declare const a = 1;
declare const b = "s" + 1;
declare let c = 1;
declare function d() { return 1; }
declare class E {
  x = 1;
  m() {}
  constructor() {}
  get y() { return 1; }
}
declare namespace N {
  const v: number;
  let w = 2;
  a;
  export function f(): void;
}
declare enum G { x = 1, y = "a".length }
declare async function h(): Promise<void>;
declare function* i(): any;
declare namespace O { declare const z: number; }
