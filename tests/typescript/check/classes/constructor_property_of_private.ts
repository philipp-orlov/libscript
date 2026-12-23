// "constructor" of an instance is a Function, whoever may call the constructor.
class Hidden { private constructor() {} }
const hidden = new Hidden();
const text: string = hidden;
const make: () => void = hidden.constructor;
