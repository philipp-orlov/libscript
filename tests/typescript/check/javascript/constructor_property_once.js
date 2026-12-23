// @allowJs: true
// @checkJs: true
// @filename: a.js
class A {
    constructor() {
        this.x = undefined;
        this.y = [];
        this.z = null;
    }
    set() { this.x = 1; this.w = undefined; }
}
new A().x.toFixed();
