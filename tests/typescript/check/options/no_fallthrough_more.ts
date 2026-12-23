// @noFallthroughCasesInSwitch: true
function f(x: number) {
  switch (x) {
    case 1:
    case 2: f(1);
    case 3: { f(2); break; }
    case 4: return;
    case 5: throw 1;
    case 6: if (x) break; else return;
    case 7: if (x) break;
    case 8: while (true) { }
    case 9: f(3);
    default: f(4);
    case 10: f(5);
  }
}
