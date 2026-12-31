// Peak steady-state throughput suite (in-script Date.now() excludes process startup)
function bench(name, fn, iters) {
    // Warmup past JIT tier-up threshold (default 5)
    const w = Math.max(1, (iters / 50) | 0);
    for (let k = 0; k < 6; k++) fn(w);
    const t0 = Date.now();
    const res = fn(iters);
    const dt = Date.now() - t0;
    if (res === undefined) throw new Error(name + " returned undefined");
    print(name + ": " + dt + " ms (chk=" + res + ")");
}

function sumLoop(n) {
    let s = 0;
    for (let i = 0; i < n; i++) s = (s + i) | 0;
    return s;
}

function arithMix(n) {
    let a = 1, b = 2, c = 3;
    for (let i = 0; i < n; i++) {
        a = (a + b) | 0;
        b = (b ^ c) | 0;
        c = (c + (a & 255)) | 0;
    }
    return (a ^ b ^ c) | 0;
}

function fib(n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}

function objChurn(n) {
    let last = null;
    for (let i = 0; i < n; i++) {
        last = { id: i, x: i * 2, y: i * 3 };
    }
    return last.id;
}

function propRead(n) {
    const o = { a: 1, b: 2, c: 3, d: 4 };
    let s = 0;
    for (let i = 0; i < n; i++) {
        s = (s + o.a + o.b + o.c + o.d) | 0;
    }
    return s;
}

function arraySum(n) {
    const arr = [];
    for (let i = 0; i < 1024; i++) arr.push(i);
    let s = 0;
    for (let k = 0; k < n; k++) {
        for (let i = 0; i < 1024; i++) s = (s + arr[i]) | 0;
    }
    return s;
}

function doubleLoop(n) {
    let x = 1.0001;
    let y = 0.9999;
    for (let i = 0; i < n; i++) {
        x = x * 1.0000001 + y * 0.0000001;
        y = y * 0.9999999 + x * 0.0000001;
    }
    return Math.round(x * 1000);
}

bench("sumLoop_10M", sumLoop, 10000000);
bench("arithMix_5M", arithMix, 5000000);
bench("fib_30", fib, 30);
bench("objChurn_500k", objChurn, 500000);
bench("propRead_2M", propRead, 2000000);
bench("arraySum_2k_1024", arraySum, 2000);
bench("doubleLoop_5M", doubleLoop, 5000000);
