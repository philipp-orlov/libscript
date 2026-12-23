// @exactOptionalPropertyTypes: true
const a: Required<{ a?: string | undefined }> = { a: undefined };
const b: Required<{ a?: string }> = { a: undefined };
const c: Required<[(string | undefined)?]> = [undefined];
type Text<T> = { [P in keyof T]-?: string | undefined };
const d: Text<{ a: 1; b?: 2 }> = { a: "1", b: undefined };
