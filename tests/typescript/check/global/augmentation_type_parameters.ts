export {};
declare global { interface WeakRef<T, U> { extra: U } interface Date { getTime(): string } }
declare const w: WeakRef<object>;
new Date().getTime().foo;
