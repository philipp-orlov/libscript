declare class Base {}
function f(x: string | number) {
    if (typeof x === "string") {
        const later = () => x.length;
        class Derived extends (x = 1, Base) {}
        return later;
    }
}
