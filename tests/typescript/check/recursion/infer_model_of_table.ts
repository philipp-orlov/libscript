// The columns of a table refer back to the table: the model is known only when all of them are.
type Simplify<T> = { [K in keyof T]: T[K] } & {};
interface Column<T = {}> { readonly table: Table; readonly _: T; }
type Req<K extends string, T extends Column> = T extends Column<{ notNull: true }> ? K : never;
interface TableConfig<C extends Column = Column<any>> { columns: Record<string, C>; }
declare class Table<T extends TableConfig = TableConfig> {
    readonly _: { readonly columns: T['columns']; };
    readonly $inferInsert: Model<Table<T>>;
}
type FromColumns<C extends Record<string, Column>> = Simplify<{ [Key in keyof C & string as Req<Key, C[Key]>]: C[Key]['_']; }>;
type Model<T extends Table> = FromColumns<T['_']['columns']>;
declare class OwnTable<T extends TableConfig<OwnColumn<any>> = TableConfig<OwnColumn<any>>> extends Table<T> {}
interface OwnColumn<T = {}> extends Column<T> { readonly table: OwnTable; }
export const a: [OwnTable["$inferInsert"]] = 0;
