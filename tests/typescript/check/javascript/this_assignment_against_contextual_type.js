// @allowJs: true
// @checkJs: true
// @filename: a.js
/** @type {{ a(): void; b?(n: number): number; }} */
const o1 = {
    a() {
        this.b = n => n;
    }
};
