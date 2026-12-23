// A lone surrogate is a character of its own, and a pair of them in a template is one character.
const same: "\uD800" = "\uD800";
const other: "\uD800" = "\uDC00";
type Joined = `${"\uD83D"}${"\uDE00"}`;
const smile: Joined = "😀";
type Apart = `${"\uD83D"}-${"\uDE00"}`;
const apart: Apart = "\uD83D-\uDE00";
