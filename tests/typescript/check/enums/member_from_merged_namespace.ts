// The value of a member may come from a namespace that merges with the enum.
namespace Shape { export class Circle {} }
enum Shape { First = Shape["Circle"] }
