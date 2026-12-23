declare function schema<Columns, Extra = { [K in keyof Columns]?: unknown }>(
    columns: Columns,
    extra: { [K in keyof Extra]: K extends keyof Columns ? Extra[K] : never },
): Extra;
const made = schema({ value: 0 }, { value: "text" });
const good: string = made.value;
const bad: number = made.value;
