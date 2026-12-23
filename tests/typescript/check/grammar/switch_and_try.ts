switch (1 as number) { default: case 2: default: }
try { } catch (e: number) { }
try { } catch (e: unknown) { }
try { } catch (e: any) { e.x; }
try { } catch (e) { e.x; }
try { } catch ({ message }) { message; }
try { } catch (e) { let e = 1; }
try { } catch (e = 1) { }
throw
  new Error();
label: function f() {}
