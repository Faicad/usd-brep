# SMLib 编译为 WASM 并导入微信小程序 — 完整说明

> 用户原始需求（逐字记录）：
>
> 「成功了。请写一份说明文档，说明你是如何编译wasm并导入小程序里的」
>
> 背景：本文写作前，SMLib 内核已在微信真机（iOS, WeChat 8.0.79, 基础库 3.17.4）上
> 完整跑通「加载 1.53MB .wasm.br → 创建上下文 → 两次 createBox → 布尔并集」全链路。

本文记录把 `usd-brep` 的 SMLib + SM_API（约 73 万行 C++）编译成微信小程序可用的
WASM 模块的完整过程，包括每一个踩过的坑。所有脚本都在 `wasm-probe/` 目录下可复现。

## 最终结果

| 阶段 | 体积 |
|---|---|
| 链接后 raw wasm | 6.77 MB |
| wasm-opt `-O4` 后 | ≈ 同级 |
| **brotli（质量 11）** | **1.53 MB** |
| 小程序总包（含页面与加载器） | 1.8 MB（微信单包上限 2 MB） |

## 0. 环境

- Windows 本机（无需 docker / WSL）
- emsdk（`C:\emsdk`）：提供 `emcc` / `emcmake` / `wasm-opt`（binaryen）
- Node.js 22（仅用于 brotli 压缩与验证脚本，`zlib.brotliCompressSync` 原生支持）
- 微信开发者工具（CLI + GUI），`miniprogram-automator`（模拟器自动化验证）

## 1. 源码层面的三个关键决策

### 1.1 tbb 零桩化

SMLib 唯一的第三方依赖是 Intel TBB（并行算法 + 可扩展内存分配器）。检查源码发现
**全部 tbb 代码都包在 `SM_USE_TBB` / `SM_USE_TBB_SCALABLE` 宏里**，而 premake 构建
从不定义这两个宏（仅链接 tbb 库）。因此编译时**不定义这两个宏即可完全绕过 tbb**，
不需要写任何桩代码——单线程语义完整保留。这就是“tbb 桩化”的实际形态：零行代码。

### 1.2 排除数据交换与平台文件

按需求剔除 IO / USD 相关 API：

- `SM_API/src/SmApiImportExport.cpp`（Brep 文件读写）——不编译（后因缺 include
  被迫补编时用 `-include SmApiGeneral.h` 强制头解决，未改源码）
- USD 层（`SM_API_USD` 等）根本不在编译范围内
- 跳过 `SmDllMain.cpp`（DLL 入口）、`StdAfx.cpp`（预编译头）

注意：`SmGraphicsExtern.cpp` **不能跳过**——`SmPolygonSLAOutput` 的实现在这里，
被 `SmPoly` 等引用，跳过会导致链接期 undefined symbol（用 `--no-entry` + 引用拉取
时不会暴露，一旦全量保留就会暴露）。

### 1.3 预处理宏

照抄 premake5.lua 的 release 配置：

```
-DSM_NO_DEBUG_CODE -DSM_NO_GFX_OUTPUT_CODE -DSM_GRAPHICS_CALLBACKS=1 -DNDEBUG -DNOMINMAX
-std=c++17
```

## 2. 编译（233 个 .cpp → .o）

每文件一条 emcc 命令（`wasm-probe/compile-all.ps1`，8 路并行）：

```
emcc -c <file.cpp> -o <file>.o
  -I source/SMLib/inc -I source/SM_API/inc
  -std=c++17
  -sDISABLE_EXCEPTION_CATCHING=0     ← 关键，见 §4
  -O2
  -DSM_NO_DEBUG_CODE -DSM_NO_GFX_OUTPUT_CODE -DSM_GRAPHICS_CALLBACKS=1
  -DNDEBUG -DNOMINMAX
```

- `SmGraphicsExtern.cpp` 也编译（单独一条命令，同 flags）
- `SmApiImportExport.cpp` 编译时额外加 `-include SmApiGeneral.h`
- 全部 233 个文件一次通过，产物在 `wasm-probe/obj/`

坑：**Windows 命令行长度限制**——234 个 .o 路径一次传给 emcc 会超限报“命令行太长”，
必须用响应文件（`@link.rsp`，每行一个参数）。

坑：响应文件里的反斜杠路径会被当作转义符吃掉（`C:gitnew...`），**rsp 里的路径一律用正斜杠**。

## 3. 链接（.o → 独立 wasm）

`wasm-probe/link-rsp.ps1` 生成 `link.rsp` 后执行 `emcc @link.rsp`：

```
<234 个 .o 路径>
-o out/smlib_standalone.js          ← 输出 .js（同时产出 .wasm）
-msimd128 -mtail-call -O3
-sSTANDALONE_WASM=1                  ← 无 JS glue 依赖，微信可直接加载
-sDISABLE_EXCEPTION_CATCHING=0       ← JS 异常模拟，见 §4
-Wl,--export-table                   ← invoke 桩需要访问函数表
-sINITIAL_MEMORY=134217728
-sMAXIMUM_MEMORY=4294967296
-sALLOW_MEMORY_GROWTH=1
-sSTACK_SIZE=5242880
--no-entry
-sEXPORTED_FUNCTIONS=@exports-api.json
```

### 3.1 导出控制（最关键的一步）

`--no-entry` 模式下链接器会做 DCE（死代码消除）：没有任何导出被引用时，**整个内核
会被删空，只剩 163 KB 运行时**。第一次链接就掉进这个坑（产物 163 KB，还以为成功）。

解法：显式导出完整 API 面。用 `llvm-nm --defined-only` 从 `SmApi*.o` 提取全部全局
符号（`T` 类型），按修饰名生成 `exports-api.json`：

- 保留：名字含 `SmApi` 的 **182 个函数**（primitives/boolean/sweep/fillet/
  tessellate/heal/queries/…，即全部建模面）
- 剔除：`SmApiImportExport.o` 的符号（文件 IO，按需求排除）
- 剔除：`_ZL*` / `ZL*` 开头的内部链接符号（`--export` 无法引用，报 symbol not found）
- 追加：`_setThrew`（JS 异常模拟必需）、`_malloc`、`_free`
- 规则：wasm 对象符号名不带前导下划线，但 `EXPORTED_FUNCTIONS` 要求带（emcc 生成
  导出名时会剥掉一个）

最后按需导出链接：5.27 MB（对比全量保留 `LINKABLE` 的 8.34 MB，DCE 帮我们砍掉
约 37%——SLC/IGES 读取、数据库 IO、射线追踪等全部被拉黑）。

坑：输出文件名写 `-o xxx.wasm` 时与 `-sEVAL_CTORS` 冲突（eval_ctors 需要 JS 文件），
**一律输出 `-o xxx.js`**，emcc 会同时产出 .wasm。

坑：`-sLINKABLE=1`（禁用 DCE）已 deprecated，且会拉出全部符号的依赖，包括你不想
要的——优先用显式 EXPORTED_FUNCTIONS。

## 4. 异常处理：真机特性矩阵决定方案

第一版用 `-fwasm-exceptions`（wasm 原生 EH，体积最小）。真机特性矩阵测试
（4 个微型探针模块，见 `wasm-probe/tiny/`）结果：

| 特性 | iOS（WeChat 8.0.79, lib 3.17.4） | 模拟器 |
|---|---|---|
| plain（无 SIMD 无 EH） | ✅ | ✅ |
| SIMD | ✅ | ✅ |
| **wasm EH** | ❌ `CompileError: invalid wasm file` | ✅ |
| SIMD+EH | ❌ 同上 | ✅ |

结论：**iOS 微信运行时不支持 wasm 异常指令**（SIMD 没问题）。因此：

- 编译/链接**去掉 `-fwasm-exceptions`**，改用 `-sDISABLE_EXCEPTION_CATCHING=0`
  （Emscripten 的 JS 异常模拟：可抛异常的跨界调用全部经由 `invoke_*` 导入函数）
- 代价：体积 5.29 → 6.77 MB（brotli 1.33 → 1.53 MB），仍 < 2 MB 包限
- JS 侧职责（微信加载器必须实现）：
  1. 为每个 `invoke_<sig>` 导入名提供桩：`try { table.get(index)(...args) } catch { setThrew(1,0) }`
  2. 为 `__cxa_*` 等其余 env 导入提供保守桩（返回 0）
  3. 实例化后把 wasm 导出的 `__indirect_function_table` 和 `setThrew` 接进桩的闭包

`invoke_*` 与 `__cxa_*` 的导入名清单用脚本从链接产物扫描（`patch-loader.cjs`），
注入加载器模板的 `__INVOKE_NAMES__` / `__ENV_STUB_NAMES__` 占位符——链接产物一变，
重跑一次脚本即可同步。

## 5. 优化与压缩

```
wasm-opt in.wasm --all-features -O4 --strip-debug --strip-producers --converge --gufa -o out.wasm
node -e "zlib.brotliCompressSync(buf, {params:{[BROTLI_PARAM_QUALITY]:11,[BROTLI_PARAM_LGWIN]:22}})"
```

- `--all-features` 必须：binaryen 默认不开 EH/SIMD 特性校验，会报 validator error
- brotli 质量 11 + LGWIN 22，压缩比稳定在 ~24%（与 OCCT 实测一致）
- 微信 `WXWebAssembly` 原生支持 `.wasm.br`（基础库 ≥ 2.14.0），无需自己解压

## 6. 小程序工程结构

```
wechat-demo/
  project.config.json      # appid 必须是真实小程序 AppID
  app.json                 # pages/index
  pages/index/             # 测试页：特性矩阵 + 内核布尔链路
  cad/smlib-loader.js      # 加载器（含 231 个 invoke 桩 + 8 个 env 桩）
  packages/cad/
    smlib_standalone.wasm.br   # 1.53 MB 内核
    tiny_*.wasm.br             # 特性矩阵探针（保留用于回归）
```

关键平台事实（WXWebAssembly 官方文档）：

- `instantiate(path)` **只接受代码包内路径**，不支持网络 URL —— CDN 加载绕不过 2 MB 限制
- `.wasm.br` 支持（基础库 ≥ 2.14.0）；Worker 内可用（≥ 2.15.0），但 **wasm 文件不能
  放 worker 目录**（worker 目录只打包 .js）
- SIMD 需要微信客户端 ≥ 8.0.25
- iOS 暂不支持 Global 导出（我们的产物只导出 memory/table/func，实测无碍）
- wasm 异常（wasm EH 指令）：文档未承诺支持，真机实测 iOS 不支持 → §4 的 JS 模拟方案

### 6.1 加载器核心（`cad/smlib-loader.js`）

```
imports = { wasi_snapshot_preview1: <8 个空实现>, env: {invoke 桩 + __cxa 桩} }
WXWebAssembly.instantiate("/packages/cad/smlib_standalone.wasm.br", imports)
  → state.table = exports.__indirect_function_table
  → state.setThrew = exports.setThrew
  → 按 Itanium 修饰名查找导出（"_Z14SmApiCreateBoxRK10SmVector3ddddRP6SmBrep" 等）
  → 封装 createBox / booleanUnion 等 Promise API
```

`SmApiStatus` 是 `long`，**成功值是 1000（`SM_SUCCESS`），不是 0**（`SmMessages.h:45`）。

结构体传参用共享内存：wasm 导出 memory，JS 侧在约定偏移（本例 64 MB 草稿区）写
`SmVector3d`（3 个 double）、调 API、读 `SmBrep*` 出参。生产化建议改为 wasm 侧
导出 malloc/free 正式分配。

## 7. 验证（三层）

1. **Node 冒烟**（`smoke-test-jseh.cjs`）：纯 `WebAssembly.instantiate` + 桩 import
   跑通建模链路——与微信 API 同构，本地秒级反馈
2. **开发者工具模拟器**（`miniprogram-automator`）：`cli auto --auto-port 9420` +
   automator 连接，驱动真实小程序页面点击按钮、读回 `setData` 数据（本次靠它发现
   并修复了 `.br` 路径 bug）
3. **真机预览**：`cli preview --qr-format image --qr-output xx.png` 出二维码扫码。
   页面结果自动复制到剪贴板，直接粘贴回来

## 8. 踩坑清单（速查）

| 坑 | 症状 | 解法 |
|---|---|---|
| 响应文件反斜杠 | `C:gitnew...: No such file` | rsp 内路径用正斜杠 |
| 命令行超长 | `命令行太长` | emcc @response-file |
| `--no-entry` + 无导出 | wasm 只有 163 KB | 显式 EXPORTED_FUNCTIONS |
| `--export` not found | wasm-ld 报 `_ZL*` 找不到 | 剔除内部链接符号 |
| `-o xxx.wasm` | eval_ctors TypeError | 输出 `-o xxx.js` |
| wasm-opt validator | `try requires exception-handling` | 加 `--all-features` |
| LLVM `-std=c++17` 编 .c | `invalid argument` | 文件改 .cpp |
| SIMD intrinsic | `unknown type __int32x4_t` | 用 `<wasm_simd128.h>` 的 `v128_t`/`wasm_i32x4_*` |
| `.br not found` | 页面报路径错误 | 包内路径以 `/` 开头且与实际目录一致 |
| 真机 `wx://not-found` 白屏 | AppID 类型不对 | 必须用真实小程序 AppID（公众号/测试号不行） |
| 真机 `invalid wasm file` | iOS 不支持 wasm EH | §4 JS 异常模拟方案 |
| Node spawn .cmd | `EINVAL` | 经 cmd.exe 包装或改用 .ps1 |

## 9. 复现脚本索引（均在 `wasm-probe/`）

| 脚本 | 作用 |
|---|---|
| `compile-all.ps1` | 233 个源文件并行编译 |
| `make-exports-api.ps1` | llvm-nm 提取 SmApi* 修饰名生成 exports-api.json |
| `link-rsp.ps1` | 生成 link.rsp 并链接 standalone wasm |
| `brotli-standalone.cjs` | 内核压缩进小程序包 |
| `patch-loader.cjs` | 扫描 import 段，注入 invoke/env 桩清单到加载器 |
| `smoke-test-jseh.cjs` | Node 冒烟（JS-EH 版） |
| `tiny/` | 真机特性矩阵探针（plain/simd/eh/full） |
| `wasm-imports.cjs` / `wasm-exports-info.cjs` / `check-standalone.cjs` | 产物 import/export 审计 |

## 10. 遗留与生产化建议

- 草稿区用固定偏移（64 MB），生产应导出 wasm 侧 malloc/free
- `SmApiGetOrCreateContext` 是进程级全局单例，多实例需改造
- 体积优化空间：真实按需导出（进一步收紧 API 面）、`-Oz`、`-fno-rtti`（SMLib 有
  自建类型系统，RTTI 使用可查）——当前 1.53 MB 已达标，未做
- 基础库固定 2.33.0（3.11.x 在真机有过 `wx://not-found` 回归报告，见
  wechatide-skill 调查记录；2.x 对 WXWebAssembly/.wasm.br 完全够用）
- 233 个文件编译约 10–20 分钟（8 路并行），链接约 5 分钟，可进 CI
