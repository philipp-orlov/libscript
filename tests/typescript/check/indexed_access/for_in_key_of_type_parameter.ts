function a<T, K extends Extract<keyof T, string>>(t: T, k: K, v: T[K]) { t[k] = v; const s: string = t[k]; }
function b<T>(t: T) { for (const key in t) { const s: string = key; const n: null = t[key]; } }
function c<T extends object>(t: T) { for (const key in t) { const n: null = t[key]; } }
