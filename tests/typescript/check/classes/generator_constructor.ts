class Plain { *constructor() { } }
class Static { static *constructor() { } }
class Async { async *constructor() { } }
class Overload { *constructor(): any; }
class RestFirst { *constructor(...a, b) { } }
declare class Ambient { *constructor(): any; }
abstract class Abstract { abstract *constructor(): any; }
const o = { *constructor() { } };
class Quoted { *"constructor"() { } }
