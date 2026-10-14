Page({
  data: {
    lines: ["点击按钮开始特性矩阵测试"],
    report: "",
    busy: false,
  },
  append(line) {
    this.setData({ lines: this.data.lines.concat(line) });
  },
  copyResult() {
    if (!this.data.report) return;
    wx.setClipboardData({ data: this.data.report });
  },
  async runTest() {
    if (this.data.busy) return;
    const report = [];
    this.setData({ busy: true, lines: ["特性矩阵测试..."], report: "" });

    const variants = [
      { name: "plain", path: "/packages/cad/tiny_plain.wasm.br" },
      { name: "simd", path: "/packages/cad/tiny_simd.wasm.br" },
      { name: "eh", path: "/packages/cad/tiny_eh.wasm.br" },
      { name: "simd+eh", path: "/packages/cad/tiny_full.wasm.br" },
    ];
    const sys = wx.getSystemInfoSync();
    report.push("platform=" + sys.platform + " lib=" + sys.SDKVersion + " WeChat=" + sys.version);

    for (const v of variants) {
      try {
        const res = await WXWebAssembly.instantiate(v.path, {
          wasi_snapshot_preview1: {
            args_get: () => 0, environ_get: () => 0, environ_sizes_get: () => 0,
            clock_time_get: () => 0, proc_exit: () => { throw new Error("exit"); },
            fd_close: () => 0, fd_seek: () => 0, fd_write: () => 0, fd_read: () => 0,
          },
          env: {
            emscripten_notify_memory_growth: () => {},
            __syscall_dup3: () => 0,
          },
        });
        const ex = res.instance.exports;
        const add = ex.add || ex._add;
        const r = add ? add(2, 3) : "no-add-export";
        const line = v.name + ": PASS add=" + r;
        report.push(line);
        this.append(line);
      } catch (e) {
        const msg = e && e.message ? e.message : String(e);
        const line = v.name + ": FAIL " + msg.slice(0, 100);
        report.push(line);
        this.append(line);
      }
    }

    try {
      const smlib = require("../../cad/smlib-loader.js");
      const t0 = Date.now();
      const api = await smlib.loadSmlib("/packages/cad/smlib_standalone.wasm.br");
      report.push("kernel: PASS load=" + (Date.now() - t0) + "ms");
      this.append("内核加载 ✅ " + (Date.now() - t0) + " ms");
      const box1 = api.createBox(0, 0, 0, 10, 20, 30);
      const box2 = api.createBox(5, 5, 5, 5, 5, 5);
      const fused = api.booleanUnion(box1, box2);
      report.push("kernel-boolean: PASS brep=0x" + fused.toString(16));
      this.append("布尔并集 ✅ brep=0x" + fused.toString(16));
    } catch (e) {
      const msg = e && e.message ? e.message : String(e);
      report.push("kernel: FAIL " + msg.slice(0, 150));
      this.append("内核 ❌ " + msg.slice(0, 120));
    }

    const text = report.join("\n");
    this.setData({ report: text, busy: false });
    wx.setClipboardData({ data: text });
    this.append("—— 结果已复制到剪贴板，直接粘贴发送 ——");
  },
});
