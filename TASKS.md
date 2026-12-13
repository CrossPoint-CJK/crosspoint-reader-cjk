# TASKS — CJK flash 策略与内存/加载优化

目标：让 CJK 相关路径的 flash 占用、flash 读取次数、翻页耗时和堆分配同时变好，且不改变渲染输出。约束见 `AGENTS.md` 与 `docs/fork-features.md`。

## 度量（开工前实测，改动后对比）

| 指标 | 现状（实测/静态统计） | 目标 | 测量方式 |
|---|---|---|---|
| 内置 CJK 字形表字节 | 798,750 B（8/10/12 各 2 款 + 20px） | 去掉无人引用的 61,610 B | 统计 `lib/GfxRenderer/cjk_ui_font_*.h` 三个数组长度 |
| 12pt 内置 CJK 单字 flash 读 | ≈1,196 次（每像素 1 次 + 全零扫描 + 表查找） | ≤200 次 | 主机计数测试（`pgm_read_byte` 桩计数） |
| 内置 CJK 单字二分查找 | 4 次（hasGlyph + width + glyph + width） | ≤1 次 | 同上 |
| `truncatedText` 每次调用堆分配 | 2 + log2(n) 次，尺寸离散 | ≤2 次，与长度无关 | 主机 `operator new` 计数 |
| CJK 页翻页 `total=` 中位数 | 待真机基线（T6） | 下降 ≥20% | device_test 固件 + 串口日志 |

## 任务

### T1 门禁 runner
- 建 `test/run_gate.py`：读 `test/gate_tests.txt`，跑 clang-format 检查、生成前置产物、机械检查脚本、`git diff --check`；默认再加 `pio run -e default`，`--fast` 跳过构建。pio 依次从 `PLATFORMIO`、PATH、主检出 `.venv/bin/pio` 查找。
- 完成标准：`python3 test/run_gate.py --fast` 在干净主分支退出 0；在 `.cindy-worktrees/dev-1` 里跑同样命令也退出 0。
- 依赖：无。改动文件：`test/run_gate.py`。

### T2 删除 20px 表的死数据
- `lib/GfxRenderer/cjk_ui_font_20.h` 的 `CJK_UI_GLYPHS` 与 `CJK_UI_GLYPH_WIDTHS` 无任何调用方（只有 `hasCjkUiGlyph` 与尺寸常量在用），删掉这两个数组与 `getCjkUiGlyph`/`getCjkUiGlyphWidth`，保留 codepoints、尺寸常量与 `hasCjkUiGlyph`。
- 生成器模板 `scripts/generate_cjk_ui_font.py` 同步：20px 不再可能被重新生成成带位图的形态；若该表已不由生成器维护，在头注释写清来源。
- 新增 `scripts/check_dead_cjk_font_tables.py`：断言每个 `cjk_ui_font_*.h` 里的位图/宽度数组都被 `lib/` 或 `src/` 引用到，否则非 0 退出；在改动前后各跑一次留证据。
- 完成标准：`python3 scripts/check_cjk_ui_font_charset.py` 与新增检查脚本均退出 0；`python3 test/run_gate.py --fast` 退出 0；`pio run -e default` 通过。
- 依赖：无。改动文件：`lib/GfxRenderer/cjk_ui_font_20.h`、`scripts/`。

### T3 内置 CJK 字形按行读 flash
- `renderBuiltinCjkGlyph`（`lib/GfxRenderer/GfxRenderer.cpp`）改为每行读一次字节、按位展开，替换"每像素一次 `pgm_read_byte`"；全零扫描与绘制共用同一遍读取，不重复扫。
- 保持像素结果与 advance 完全一致（含 baseline、宽度、空白字形跳过）。
- 新增主机计数测试：用 `pgm 桩 + 计数` 统计单字 flash 读次数，断言 12pt ≤200，并与改动前的实现对比（改动前 ≈1,196）。
- 完成标准：新增测试在改动后通过、在改动前的实现上失败（把旧实现留在测试里做对照）；`pio run -e default` 通过；真机 CJK 界面正常、翻页不变慢。
- 依赖：T1。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`test/`。

### T4 去掉渲染阶段的重复二分查找
- `TextFallbackGlyph` 携带已解析的内置字形指针与 advance，`renderTextFallback` 不再重查（现在每字 4 次二分）。
- 未预热的 `halfScale` 路径保持现有缩放语义；SD/外部字体路径不变。
- 完成标准：主机测试证明同一字符一次 drawText 内 `findGlyphIndex` 调用 ≤1 次；像素输出与 T3 后一致；`pio run -e default` 通过。
- 依赖：T3。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`lib/GfxRenderer/GfxRenderer.h`、`test/`。

### T5 `truncatedText` 去掉每步堆分配
- 非 SD 路径的二分不再每步构造 `candidate` 字符串：用前缀宽度累加 + 省略号宽度算术比较；`item` 直接引用调用方文本，不复制。
- 边界（空串、纯 ASCII、RTL 分支、`maxWidth<=0`）行为不变。
- 完成标准：主机 `operator new` 计数测试证明每次调用分配次数 ≤2 且与文本长度无关；`test/run_gfx_truncated_text_binary_search_test.py` 通过；`pio run -e default` 通过。
- 依赖：T1。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`test/`。

### T6 真机翻页基线与回归
- 写 `test/run_device_cjk_bench.py`：用 `device_test` 固件经串口注入翻页，采集 `Page render: prewarm=…bw_render=…display=…total=…` 的中位数与最大值；输出 markdown 表。
- 记录改动前基线，T3/T4 合并后再测一次，写进 TASKS.md 顶部度量表。
- 需要人提供：SD 卡里已有的中文 EPUB（一份即可）；没有就用内置 CJK 界面的设置页翻页代替，并注明口径。
- 完成标准：两次测量结果与统计口径都在 TASKS.md 顶部，命令可复现。
- 依赖：T1。改动文件：`test/`。

### T7 文档
- `docs/fork-features.md` 增补：内置 CJK 字形表的链接约束（哪张表允许删位图、为什么 20px 只留 codepoints）、渲染热路径禁止逐像素 flash 读与逐字符堆分配；`docs/cjk-fonts.md` 补一段给字体维护者的说明。
- 完成标准：`python3 test/run_gate.py --fast` 退出 0；文档改动只新增约束，不改既有不变量。
- 依赖：T2、T3、T4。

## 状态

- [ ] T1
- [ ] T2
- [ ] T3
- [ ] T4
- [ ] T5
- [ ] T6
- [ ] T7

## 登记（改动前就有，不修）

- `test/run_*.py` 9 套在基线失败：4 套依赖缺失的生成物/子模块或网络（`run_external_font_display_path_test.py`、`run_files_page_vm_harness_test.py`、`run_font_manifest_streaming_test.py`、`run_generate_font_manifest_test.py`、`run_secure_http_header_memory_test.py`），其余为基线缺陷或环境（`run_sd_font_reader_size_test.py` 缺 `<algorithm>` 的 IWYU 问题等）。
- `CjkUiFont20` 的码位集比 8/10/12 少 11 个；使用它的三条路径（`renderCharUiCjk`/`renderCharUiNonCjk`/`renderCharReader`）目前无调用方，故暂不可达。
- `GfxRenderer::renderChar` 及其三个 helper 是死代码。
