function f(v: unknown) {
    const takes = (record: Record<string, string>) => {};
    takes(v || {});
    takes({});
}
