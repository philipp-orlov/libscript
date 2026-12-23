type A = string | () => void;
type B = () => void | string;
type C = keyof () => void;
type D = (() => void)[];
type E = () => void[];
type F = string | new () => void;
type G = string & abstract new () => void;
type H = (string) => void;
type I = (string, number?) => void;
