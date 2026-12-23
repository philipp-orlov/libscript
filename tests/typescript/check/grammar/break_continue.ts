break;
continue;
outer: for (const x of [1, 2]) {
  inner: for (const y of [3]) {
    if (x > y) continue outer;
    if (y > x) break inner;
  }
}
while (true) {
  (() => { break; })();
  break missing;
}
label: {
  break label;
}
label2: {
  continue label2;
}
function f() {
  switch (1) { case 1: continue; }
}
dup: while (true) { dup: while (true) { break dup; } }
