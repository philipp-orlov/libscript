type Deep<T> =
    (T extends (unknown[]) ? {} : { [K in keyof T]?: Deep<T[K]> }) |
    [...Deep<T>[number][]];
function join<T>(l: Deep<T>[]): Deep<T> {
    return ["marker", ...l];
}
