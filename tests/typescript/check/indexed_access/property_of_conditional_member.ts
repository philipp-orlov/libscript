// What may become never by its type arguments is not looked up before they are known.
interface Mail { type: "mail"; from: string }
interface Chat { type: "chat"; body: string }
type Of<T, A> = A extends { type: T } ? A : never;
function f<T extends "mail" | "chat">(t: T, x: Of<T, Mail>["type"], y: "mail") { x = y; }
function g<T>(t: T, x: Of<T, Mail>["type"], y: "mail") { x = y; }
function h<T extends "mail" | "chat">(x: Pick<Of<T, Mail | Chat>, "type">, type: T, s: 7) { x = { type }; s = x.type; }
