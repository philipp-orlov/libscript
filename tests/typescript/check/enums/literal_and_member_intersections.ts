enum Level {
    Low = 1,
    High = "high",
}
type LowOne = Level.Low & 1;
type AnyHigh = Level & "high";
const low: LowOne = Level.Low;
const high: AnyHigh = Level.High;
const plain: AnyHigh = "high";
const mixed: Level & (0 | "high") = Level.High;
const wrong: Level & (0 | "high") = Level.Low;
