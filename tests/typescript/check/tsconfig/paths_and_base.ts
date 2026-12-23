// @filename: tsconfig.json
{
  "compilerOptions": {
    "module": "esnext",
    "moduleResolution": "bundler",
    "paths": {
      "@/*": ["./src/*"],
      "lib": ["./missing", "./vendor/lib"],
      "only-dts/*": ["./types/*.d.ts"],
      "bad": ["./nowhere"]
    }
  },
  "include": ["src"]
}
// @filename: src/util/a.ts
export const a = 1;
// @filename: vendor/lib.ts
export const lib = "x"; const wrong: number = lib;
// @filename: types/t.d.ts
export const t: boolean;
// @filename: src/main.ts
import { a } from "@/util/a";
import { lib } from "lib";
import { t } from "only-dts/t";
import { b } from "bad";
import { c } from "@/none";
import { a as a2 } from "./util/a";
a.foo;
lib.foo;
t.foo;
a2.bar;
const m: typeof import("@/util/a") = { a: 2 };
