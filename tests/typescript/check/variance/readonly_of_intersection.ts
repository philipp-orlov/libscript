interface Table<S extends { base: any; new: any }> {
    schema: S["base"] & S["new"];
    fixed: Readonly<S["base"] & S["new"]>;
}
interface Base { baseProp: number; }
interface New { newProp: boolean; }
declare const source: Table<{ base: Base; new: New }>;
const target: Table<{ base: Base; new: New & Base }> = source;
