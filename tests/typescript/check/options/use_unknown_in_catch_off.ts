// @useUnknownInCatchVariables: false
try {} catch (e) { e.foo.bar; const n: number = e; }
try {} catch (e: unknown) { e.foo; } Promise.reject(1).catch(e => e.foo);
