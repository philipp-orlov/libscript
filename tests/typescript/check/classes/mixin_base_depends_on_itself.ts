declare class Doc<Parent> {}
declare class BaseItem extends Doc<typeof Item> {}
declare function Mixed<Base extends new (...args: any[]) => any>(base: Base): any;
declare class Item extends Mixed(BaseItem) {}
export {};
