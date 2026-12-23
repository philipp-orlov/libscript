break;
continue;
return 1;
function f() {
  break;
  foo: while (true) { break bar; }
  continue foo;
}
if (true) else { }
do { } while true;
switch (1) { default: default: }
switch (1) { foo; case 1: }
try { }
try { } catch { } finally
throw
1;
