# TASKS — CJK flash 策略与内存/加载优化

目标：让 CJK 相关路径的 flash 占用、flash 读取次数、翻页耗时和堆分配同时变好，且不改变渲染输出。约束见 `AGENTS.md` 与 `docs/fork-features.md`。

## 度量（开工前实测，改动后对比）

| 指标 | 现状（静态统计，可复现命令见右列） | 目标 | 测量方式 |
|---|---|---|---|
| 内置 CJK 字形表字节 | 798,750 B = 60,600（20px 位图）+ 1,010（20px 宽度）+ 735,120（8/10/12 共 6 张） | 删掉无人引用的 61,610 B（**实测镜像不变**，见下） | `python3 scripts/check_dead_cjk_font_tables.py --report`（T2 建） |
| 12pt 内置 CJK 单字 flash 读 | ≈1,196 次 = 逐像素 `pgm_read_byte` 1,156 + 全零预扫描 ≤170 + 表查找 ≈20，样本 U+4E2D | ≤200 次 | 主机计数测试，桩 `pgm_read_byte` 计数（T3 建） |
| 内置 CJK 单字二分查找 | 4 次（hasGlyph、width、glyph、width） | ≤1 次/字/次 drawText | 主机计数测试（T4 建） |
| `truncatedText` 每次调用堆分配 | 2 + log2(n) 次，尺寸离散 | ≤2 次且与长度无关 | 主机 `operator new` 计数（T5 建） |
| CJK 页翻页 `total=` 中位数 | 待真机基线（T6） | 中位数下降 ≥20%，20 页有效样本 | device_test 固件 + 串口日志，口径见 T6 |

## 任务

### T1 门禁 runner
- 建 `test/run_gate.py`：读 `test/gate_tests.txt`，跑 clang-format 检查、生成前置产物、机械检查脚本、`git diff --check`；默认再加 `pio run -e default`，`--fast` 跳过构建。pio 依次从 `PLATFORMIO`、PATH、主检出 `.venv/bin/pio` 查找。
- 完成标准：`python3 test/run_gate.py --fast` 与不带参数的全量 `python3 test/run_gate.py`（含 `pio run -e default`）在本任务 worktree 都退出 0；pio 缺失时全量模式必须报错退出 1，不静默跳过。
- 依赖：无。改动文件：`test/run_gate.py`。

### T2 删除 20px 表的死数据
- `lib/GfxRenderer/cjk_ui_font_20.h` 的 `CJK_UI_GLYPHS` 与 `CJK_UI_GLYPH_WIDTHS` 无任何调用方（只有 `hasCjkUiGlyph` 与尺寸常量在用），删掉这两个数组与 `getCjkUiGlyph`/`getCjkUiGlyphWidth`，保留 codepoints、尺寸常量与 `hasCjkUiGlyph`。
- 生成器模板 `scripts/generate_cjk_ui_font.py` 同步：20px 不再可能被重新生成成带位图的形态；若该表已不由生成器维护，在头注释写清来源。
- 新增 `scripts/check_dead_cjk_font_tables.py`：对每个 `cjk_ui_font_*.h` 找出其中的位图/宽度数组（按变量名与字节数识别，不靠固定表名），断言它们能在 `lib/` 与 `src/` 的 `.cpp` 里找到引用，否则非 0 退出；`--report` 打印每张表的码位/宽度/位图字节数（度量表就靠它复现）。脚本落在 `scripts/check_*.py` 通配里，门禁会自动跑到。
- 守恒：61,610 B = 60,600（`CJK_UI_GLYPHS`）+ 1,010（`CJK_UI_GLYPH_WIDTHS`），删完由脚本 `--report` 证明。
- 只碰 UI 内置字表，不碰 reader 字体路径与 SD 字体路径。
- 完成标准：`python3 scripts/check_cjk_ui_font_charset.py`、`python3 scripts/check_ui_ascii_symbol_font_path.py`、`python3 scripts/check_dead_cjk_font_tables.py` 均退出 0；`python3 test/run_gate.py --fast` 退出 0；`pio run -e default` 通过；改动前 `check_dead_cjk_font_tables.py` 的 rc=1 原始输出贴进回报。
- 依赖：无。改动文件：`lib/GfxRenderer/cjk_ui_font_20.h`、`scripts/`。

### T3 内置 CJK 字形按行读 flash
- `renderBuiltinCjkGlyph`（`lib/GfxRenderer/GfxRenderer.cpp`）改为逐行处理：每行的每个字节只 `pgm_read_byte` 一次（12pt `bytesPerRow=5`，即每行 5 次），按位展开；全零判断与绘制复用同一遍读取。
- 保持像素结果与 advance 完全一致（baseline、实际宽度、空白字形跳过）。
- 新增主机测试：桩 `pgm_read_byte` 计数，固定样本 U+4E2D 与一个空白字形，断言 12pt 单字 flash 读 ≤200；像素一致性用改动前采集并存进测试的帧缓冲哈希 fixture 比对，不是把旧算法抄一份进测试。
- 完成标准：主机测试退出 0；fixture 哈希与改动前一致；`pio run -e default` 通过；真机中文界面逐页翻过无缺字、无错位（耗时由 T6 记）。
- 依赖：T1。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`test/`。

### T4 去掉渲染阶段的重复二分查找
- `TextFallbackGlyph` 携带已解析的内置字形指针与 advance，`renderTextFallback` 不再重查（现在每字 4 次二分）。
- 未预热的 `halfScale` 路径保持现有缩放语义；SD/外部字体路径不变。
- 覆盖 8/10/12pt × regular/bold，以及 halfScale 未预热路径、缺字与空白字形。
- 完成标准：主机测试证明同一字符一次 drawText 内 `findGlyphIndex` 调用 ≤1 次（六个字号/字重组合各一条）；帧缓冲哈希与 T3 后的 fixture 一致；`pio run -e default` 通过。
- 依赖：T3（同一文件，串行）。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`lib/GfxRenderer/GfxRenderer.h`、`test/`。

### T5 `truncatedText` 去掉每步堆分配
- 非 SD 路径的二分不再每步构造 `candidate` 字符串：用前缀宽度累加 + 省略号宽度算术比较；`item` 直接引用调用方文本，不复制。
- 边界（空串、纯 ASCII、RTL 分支、`maxWidth<=0`）行为不变。
- 完成标准：主机 `operator new` 计数对 0/ASCII/CJK/长串/RTL/`maxWidth<=0` 六个输入各断言 ≤2 次分配；`test/run_gfx_truncated_text_binary_search_test.py` 通过；`pio run -e default` 通过。
- 依赖：T4（T3/T4/T5 都改 `GfxRenderer.cpp`，必须串行，T5 排在 T4 合并之后）。改动文件：`lib/GfxRenderer/GfxRenderer.cpp`、`test/`。

### T6 真机翻页基线与回归
- 写 `test/run_device_cjk_bench.py`：用 `device_test` 固件经串口注入翻页，采集 `Page render: prewarm=…bw_render=…display=…total=…` 的中位数与最大值；输出 markdown 表。
- 口径：同一设备、同一 `device_test` 固件版本，翻 20 页同一本中文 EPUB，取 `total=` 中位数与最大值；固件 commit 哈希、书籍路径、注入方式写进输出表。基线在 T3/T4 合并前采集。
- 没有中文 EPUB 时退化口径：切到简体中文界面，在同一设置列表页翻 20 页，同样采 `total=`；报告注明"非阅读页口径"。
- 完成标准：两次测量结果与统计口径都在 TASKS.md 顶部，命令可复现；中位数与最大值都记录，不只比中位数。
- 依赖：T1。改动文件：`test/`。

### T7 文档
- `docs/fork-features.md` 增补：内置 CJK 字形表的链接约束（哪张表允许删位图、为什么 20px 只留 codepoints）、渲染热路径禁止逐像素 flash 读与逐字符堆分配；`docs/cjk-fonts.md` 补一段给字体维护者的说明。
- 完成标准：`python3 test/run_gate.py --fast` 退出 0；文档改动只新增约束，不改既有不变量。
- 依赖：T2、T3、T4、T5。

## 状态（2026-12-13 15:2x）

- [x] T1 门禁 runner（merge af045d40；589ad81a 修两处 staged 漏检）
- [x] T2 删 20px 死表 + dead-table 检查（merge ab335273；fedc8b8c 加 `--report`）
- [x] T3 内置 CJK 按行读 flash（merge 183df7ba；1,204 → 191 次/字）
- [x] T10 版本串 ≤31 字节（merge b9243537）
- [x] T11 fork 契约文档（merge 31e433a9）
- [x] T14 门禁构建串行化（merge dd16ed00）
- [ ] T9 码点扫描（def6f85d 已修两处；剩 MAX_GROUPS 边界修复在途）
- [ ] T12 advance 表分块（f21b8cf6 待审）
- [ ] T15 布局层无逐词分配（53b01159 真实现通过，测试证据被打回重做）
- [ ] T13 页 arena 有限预取（未开工）
- [ ] T17 多环境构建验证（在途）
- [x] T6 基准脚本（b023f9b5，待按 reviewer 意见改造）
- [x] T7 由 T11 取代

## 登记（改动前就有，不修）

- `test/run_*.py` 9 套在基线失败：4 套依赖缺失的生成物/子模块或网络（`run_external_font_display_path_test.py`、`run_files_page_vm_harness_test.py`、`run_font_manifest_streaming_test.py`、`run_generate_font_manifest_test.py`、`run_secure_http_header_memory_test.py`），其余为基线缺陷或环境（`run_sd_font_reader_size_test.py` 缺 `<algorithm>` 的 IWYU 问题等）。
- `CjkUiFont20` 的码位集比 8/10/12 少 11 个；使用它的三条路径（`renderCharUiCjk`/`renderCharUiNonCjk`/`renderCharReader`）目前无调用方，故暂不可达。
- `GfxRenderer::renderChar` 及其三个 helper 是死代码。

## 真机实测（2026-12-13，device_test 固件，中文 EPUB）

仓库根 `git log -1` 时的 master（`da4ab480` + T1 之外无改动），设备 `/dev/ttyACM0`，串口命令 `CMD:INPUT:<BUTTON>:TAP`。

```
[MEM] Free: 16064 bytes, Min Free: 7716 bytes, MaxAlloc: 11252 bytes
[ERS] Interactive page render (generation 13)
[INF] [ERS] SD font prewarm unavailable; rendering page through bounded overflow cache
```

翻页时每一页都走 overflow 逐字读取路径，堆余量最低到 **7,716 字节**、最大连续块 **11,252 字节** —— 低于 wolfSSL 握手需要的 21,492 字节。这与 `FontCacheManager::recordText` 把整页文本拼进 `std::string scanText_`（2KB 起步、按页增长、翻页后 `shrink_to_fit`）的形态吻合：变尺寸大块重分配正好发生在 `SdCardFont::prewarm` 申请页字形 arena 之前。

## 追加任务

### T8 真机证据与复测脚本（并入 T6）
- 用本目录的实测口径：`CMD:INPUT:CONFIRM:TAP` 打开最近中文书，`CMD:INPUT:RIGHT:TAP` 翻 20 页，采集 `[ERS]`/`[MEM]` 行。
- 完成标准：`test/run_device_cjk_bench.py` 跑一遍输出上面三类统计；基线写在 T6。

### T9 扫描阶段不再拼接整页字符串
- `FontCacheManager` 扫描时改为收集**去重码点**到固定容量数组（`SdCardFont::MAX_PAGE_GLYPHS` 上限，2KB），不再 `scanText_ += text`；给 `SdCardFont` 增加按码点数组 prewarm 的入口（内部 `prewarmStyle` 已是 `const uint32_t*` 形态）。
- 目标：中文书页翻页时 `SD font prewarm unavailable` 消失；`[MEM] MaxAlloc` 在翻页瞬间不低于基线；单页 `Page render` 总耗时下降。
- 完成标准：真机同一本书同一页序复测，`prewarm unavailable` 0 次（基线 10/10 次）、`MaxAlloc` 最低值 ≥ 基线 11,252、翻页 `total` 中位数下降；主机测试证明扫描阶段分配次数为 0（预分配后）。
- 依赖：T6（脚本）、T4（同一提交线合并后）。改动文件：`lib/GfxRenderer/FontCacheManager.*`、`lib/EpdFont/SdCardFont.*`、`test/`。

## 度量修正（T2 实测，2026-12-13）

dev-2 把改动前后各构建一次对比：**固件 Flash 字节完全相同（6,202,919 B）**。`-fdata-sections` + `-Wl,--gc-sections` 早就丢掉了 20px 的位图与宽度表，所以：

- 61,610 B 是源码/静态表口径，不是可省的镜像字节。T2 的真实价值 = 删掉死表 + 新增 `scripts/check_dead_cjk_font_tables.py` 防回潮。
- 真正紧的是分区：`firmware.bin` 6,202,933 B / app 分区 6,815,744 B = **91.0%**，只剩约 600 KB。内置 CJK 表 798,750 B 全量链进镜像（8/10/12 × regular/bold 六张都被 `getBuiltinCjkFont(fontId, style)` 运行期引用，gc-sections 丢不掉；20px 只留 2,020 B 码位表）。
- 结论：要让 flash 真正下降，只能改产品口径（少链一个字号、按环境裁字形集、把某字号搬到 SD），不属于本轮任务；本轮只保证不再回潮并把 91% 这个水位记下来。

## T10 版本串长度不得撞 char[32]

- `scripts/git_branch.py` 把分支名拼进 `CROSSPOINT_VERSION`，`esp_app_desc_t.version` 是 `char[32]`；分支名 `chore/T2-drop-20px-bitmaps`（37 字符）直接编译失败。凡是长分支名的工作树都构建不了，必须先修。
- 完成标准：`test/run_git_branch_version_len_test.py` 通过（短名不变、长名截到 ≤31、非 ASCII 不产生坏字节）；在临时 40 字符分支上 `pio run -e default` 通过。
- 依赖：无。改动文件：`scripts/git_branch.py`、`test/`、`test/gate_tests.txt`。

## 全程约束：改完要能扛住上游同步

用户明确要求：上游版本更新后这些优化仍然可用。所以本批所有条目按以下方式写：

1. **新逻辑优先放仓库自有新文件**（`BuiltinCjkGlyphBlit.h`、`CjkCodepointScan.h`、`scripts/check_*.py`、`test/run_*`），上游共享文件里只留最小、可机读的接入点。
2. 上游文件里的改动只许可三类：删掉被替换的旧实现块、加一次调用、加一个新增（不改变既有签名/默认值）。**不重命名、不移动、不重排、不顺手格式化邻行**，让合并冲突面尽量小。
3. 每个条目回报必须带「上游合并时要保留的点」：碰了哪些上游文件、各改了几行、为什么不能只放新文件。
4. **T11** 在交付时把上面汇总进 `docs/fork-features.md`（该文件就是这个 fork 的行为契约与合并检查表），并在「Concise post-merge checklist」加一条本轮回归项。
   - 完成标准：`docs/fork-features.md` 新增一节列出本轮 4 处上游文件改动点与验证命令；`python3 test/run_gate.py --fast` 退出 0。
   - 依赖：T2、T3、T9、T10。

## 真机日志定位到的两个连续块需求（2026-12-13，中文 EPUB）

```
[ERR] [SDCF] Failed to allocate mini bitmap (25930 / 32882 / 37994 bytes) for style 0
[ERR] [SDCF] buildAdvanceTable: failed to allocate codepoint buffer (16384 bytes)
[MEM] Free 16064 / Min Free 7716 / MaxAlloc 11252
```

- 页字形 arena（`prewarmStyle` 的 mini bitmap）单页要 **26–38 KB 连续块**，设备只有 10–16 KB → prewarm 必然失败，overflow 路径是唯一能跑的路。**T9 不能把 prewarm 变成可用**，它只减少扫描阶段的瞬时分配。
- `buildAdvanceTableRange` 无条件 `new uint32_t[4098]` = **16,392 B**，每页调用一次，在 MaxAlloc 10–16 KB 时失败 → 整页退化为逐字读 advance。

### T12 推进表分块，不再要 16 KB 连续块
- `lib/EpdFont/SdCardFont.cpp::buildAdvanceTableRange` 改为按固定窗口（如 256 个码点 = 1 KB）累积 + 取 advance，窗口内去重；跨窗口重复只多读几次 SD，语义不变（advance 表按码点覆盖）。上限 4096 与 `hitCap` 语义保留。
- 完成标准：主机测试证明长文本（>4096 码点）下最大单次分配 ≤1 KB 且 advance 表内容与改前一致；真机上 `buildAdvanceTable: failed to allocate` 从每页多次降到 0；`pio run -e default` 通过。
- 依赖：无（与 T9 不同文件段，可并行）。改动文件：`lib/EpdFont/SdCardFont.cpp`、`test/`。

### T13 页 arena 放不下时做有限预取
- `prewarmStyle` 现有行为是全有或全无；改为：先按当前码点集算 mini bitmap 大小，若超过可用连续块（留 ≥8 KB 安全余量），按码点顺序截断到能放下的数量，只预取这批字形，返回成功 + 报告未预取数；后续缺的字形继续走 overflow。
- 完成标准：真机同一本书翻 20 页，`prewarm unavailable` 次数下降（基线 10/10）、`Page render` 总耗时不升、`MaxAlloc` 不低于基线；主机测试覆盖“预算不足时截断”的分支；`pio run -e default` 通过。
- 依赖：T12。改动文件：`lib/EpdFont/SdCardFont.cpp`、`test/`。

## T6 量测口径修正（真机）

- 翻页间隔必须大于渲染时间，否则每次渲染被下一键打断（`lock.isStale()` 提前 return），只会出现 `Interactive page render (generation N)`，拿不到结尾的 `Page render: prewarm=… total=…`。基线口径：`--inter-key-ms 6000`，≥4 条 `total=` 样本。
- 中文书之间堆占用差异大：同一固件、不同书，`Min Free` 观测到 7,716 B 与 4,792 B，`MaxAlloc` 10,740–11,252 B。基线必须注明书名/页序。
- 基线数据：5 次按键 → 3 次交互渲染，3/3 `prewarm unavailable`；`buildAdvanceTable` 与 `mini bitmap` 分配失败每页都发生。

## T14 门禁固件构建串行化

- 现象（dev-3 实测）：多 worktree 同时 `pio run` 时共享 `$HOME/.platformio` 里的 Arduino core 正在被重建，另一棵会报 `WString.h` 缺失 / `idf_component.yml` 无法还原。
- 做法：`test/run_gate.py` 的 firmware-build 阶段用独占 `fcntl.flock` 持共享锁（默认 `~/.cache/crosspoint/gate-build.lock`），拿不到就打印 `[wait]` 并阻塞（45 分钟上限）；非 POSIX 平台打印警告照旧执行；单实例不得多等。
- 完成标准：`test/run_gate_build_lock_test.py` 用假 pio 证明两个 gate 实例不重叠且出现 `[wait]`；单实例无等待；全量门禁通过。
- 依赖：T1（已合并）。改动文件：`test/run_gate.py`、`test/run_gate_build_lock_test.py`、`test/gate_tests.txt`。

## 真机崩溃定位（2026-12-13，中文书第 3 页）

`《余华作品全集(套装共13册)》`，`device_test` 固件（master + T1/T2 之前），6 秒翻页间隔：

```
[19157] [ERS] Page render: prewarm=112ms bw_render=4103ms display=1779ms total=5994ms
[30866] [ERS] Page render: prewarm=110ms bw_render=4112ms display=14ms total=4236ms
[31393] [ERR] [SDCF] buildAdvanceTable: failed to allocate codepoint buffer (16384 bytes)
[31522] [ERR] [SDCF] buildAdvanceTable: failed to allocate codepoint buffer (16384 bytes)
abort() was called at PC 0x421c8133 on core 0
Reset reason: 4 (panic)
```

`addr2line` 解出的调用链（`firmware.elf` 逐帧）：

```
operator new        (libsupc++/new_op.cc:55)  → std::bad_alloc → __terminate → abort
vector<std::string>::reserve/emplace_back
ParsedText::layoutAndExtractLines   lib/Epub/Epub/ParsedText.cpp:620
ParsedText::pushWord                lib/Epub/Epub/ParsedText.cpp:279
```

崩溃点代码（`ParsedText.cpp:619-624`）：为把整段词交给 SD 字体做 advance 预取，构造了 `std::vector<std::string> sdCardWords`，每个词一次堆分配；此时堆只剩 ~8 KB，扩容失败 → `bad_alloc` → 异常被禁用 → terminate → abort。

### T15 布局阶段不得因 bad_alloc 终止
- 把 `sdCardWords`（`std::vector<std::string>`）换掉：给 `renderer.ensureSdCardFontReady(...)` 增加按「arena + offsets/lengths」或 `std::span<const std::string_view>` 接收的入口，直接复用 `ParsedText` 已有的 `wordArena/wordOffsets/wordLengths`，不再逐词建 string。
- 审计 `lib/Epub/Epub/ParsedText.cpp` 里其他「每段建 `std::vector<std::string>`」的位置，列出并说明是否同类风险（只登记不改）。
- 完成标准：主机测试用桩 renderer 造一段 N=500 词的段落，断言 `layoutAndExtractLines` 在 SD 预取这一步的堆分配次数 ≤ 常数（与 N 无关，改前 ≈N+1）；下游收到的码点集合与改前一致；真机同一本书翻 20 页不再出现 `abort()`/`Reset reason: 4`（基线：第 3 页崩溃）；`pio run -e default` 通过。
- 依赖：T12 完成后同一文件线更顺（可并行，改的是不同文件）。改动文件：`lib/Epub/Epub/ParsedText.cpp`、`lib/GfxRenderer/GfxRenderer.*`（仅新增重载）、`test/`。

## 真机基线（2026-12-13，device_test，master + T1/T2，8 秒翻页间隔）

书：《余华作品全集(套装共13册)》，同一位置起翻，6 页样本全部完整渲染。

| 指标 | 值 |
|---|---|
| `total` 中位数 | 4,739.5 ms |
| `total` 最大值 | 6,286 ms |
| `Min Free` 最低 | 1,608 B |
| `MaxAlloc` 最低 | 5,108 B |
| `SD font prewarm unavailable` | 6/6 页 |
| `buildAdvanceTable` 分配失败 | 每页发生（16,384 B 请求） |
| 6 秒间隔复跑 | 6 页里 <2 页完整，第 3 页 `abort()` / `Reset reason: 4` |

结论：reading 时最大连续块只有 5 KB 量级，页渲染 4.7–6.3 秒全部走 overflow 逐字读；任何"降内存崩溃 / 提速度"的改动都必须对着这组数字验。

### T12/T15 文件分工（避免两个分支互相踩）

- **T12（dev-3）**：只改 `SdCardFont.cpp` 里 `buildAdvanceTableRange` 的**函数体**（16 KB 一次性申请 → 固定 1 KB 窗口），不碰公开 API 声明。
- **T15（dev-2）**：允许给 `lib/EpdFont/SdCardFont.{h,cpp}` **新增**无拷贝重载（arena + 活跃词偏移 / `std::span<const std::string_view>`）与一个专用迭代器；**不得修改 `buildAdvanceTableRange` 函数体**，不得改既有两个入口；`ParsedText.cpp` 只改那一处调用。
- 合并顺序：T12 先合，T15 再 `git merge master` 解冲突。
- 禁止的两条错路：把 arena 当整段字符串（词间有 NUL、`replaceWord`/断词会让偏移失效）；逐词调用公开入口（反复申请 16 KB、破坏整段去重与空格/连字符/RTL 语义）。

### T17 多环境构建验证 + 生成物复位

- 风险：不同环境的 `custom_i18n_languages` 会让 `scripts/gen_builtin_cjk_font.py` **就地重写**受版本控制的 `cjk_ui_font_*.h`；本轮改了字表与渲染路径，但目前只验过 `default`/`device_test`。
- 做法：依次构建 `gh_release`、`gh_release_tc`、`slim`、`sticky`，逐项记录成功/失败、耗时、Flash/RAM；每个环境后检查 `git status --short lib/GfxRenderer/`；全部跑完后 `python3 scripts/gen_builtin_cjk_font.py` 复位，再跑 `check_cjk_ui_font_charset.py` 确认 1021×6 与工作区干净。
- 完成标准：四个环境逐项表 + 复位前后 charset 输出 + `run_gate.py --fast` 通过；失败则原文回报 BLOCKED，不改产品代码。

### T18 扫描槽溢出日志要反映全部被跳过的字体

- 来源：T9 终审的待修项（`FontCacheManager.cpp:78-82`）。当前只在第一个无槽字体时打一次日志，后续被跳过的 fontId 完全没有记录。
- 做法：一次扫描内累计被跳过的字体（数量或 ID 列表），在 `endScanAndPrewarm` 结束前打一次汇总日志；不要每字一行，也不要每个字体一行。
- 完成标准：同一 scope 内溢出的 E、F、G 都在那一条日志里被计入（新增用例断言日志内容包含被跳过数量）；`run_gate.py` 全量通过。
- 依赖：T9（已合并）。改动文件：`lib/GfxRenderer/FontCacheManager.cpp`、`test/cjk_codepoint_scan/*`。

## 真机复测（2026-12-13 16:0x，master = T9 + T15 + T3 + T2 + T1 + T14，device_test 固件）

同一本《余华作品全集(套装共13册)》，20 次翻页（6.5 s 间隔，自适应处理章节选择页）：

| 指标 | 基线（改前） | 复测（改后） |
|---|---|---|
| `total` 中位数 | 4,739.5 ms | **525 ms** |
| `total` 最大值 | 6,286 ms | 2,291 ms |
| `bw_render` 中位数 | 4,103 ms | **130 ms** |
| `prewarm` | 6/6 页失败 | **0/20 失败**（中位 345 ms） |
| `abort()` / `Reset reason: 4` | 第 3 页 abort | **0** |
| `buildAdvanceTable: failed to allocate` | 每页多次 | **0** |
| `Failed to allocate mini bitmap` | 每页 | **0** |
| `Min Free` 最低 | 1,608 B | 10,272 B |
| `MaxAlloc` 最低 | 5,108 B | 4,596 B（但三类分配失败均为 0） |

机制：T12 拿掉 16,392 B 的推进表申请、T9 拿掉扫描字符串与码点堆副本、T15 拿掉每词 `std::string` 后，页字形 arena 能装下 → prewarm 从"必然失败"变成"每页成功"，渲染不再走逐字 SD 读的 overflow 路径。**这是 9 倍中位耗时差的来源，不是调试偏差。**

口径限制（诚实标注）：改前基线是同一本书的不同起始位置（书内 NVS 记忆位置不同），未做同页逐页对照；但"prewarm 可用率 0/6 → 20/20""每页分配失败 → 0""abort → 0"是定性差异，不受页序影响。

### T13 取消（前提消失）

T13 原本要解决"页 arena 放不下 26–38 KB，预取整体失败"。真机复测（见上）显示：T9/T12/T15 合入后 prewarm 20/20 成功、`Failed to allocate mini bitmap` 归零、单页中位 525 ms。前提已不成立，**不再实现有限预取**，避免为不存在的问题加一条上游分叉路径。若将来换更密的字库或更大字号导致 arena 再装不下，再按 T13 原方案重启。

## 多环境构建验证结果（2026-12-13 16:5x，base 191a1c13）

| 环境 | 结果 | Flash | RAM |
|---|---|---|---|
| `gh_release` | SUCCESS | 89.5–92.5% 区间内 | 18.0% |
| `gh_release_tc` | SUCCESS | 同上 | 18.0% |
| `slim` | SUCCESS | 同上 | 18.0% |
| `sticky` | SUCCESS | 同上 | 21.1% |

- 四个环境 0 报错、0 条仓库代码警告；均未就地改写六张 `cjk_ui_font_*.h`。
- `scripts/gen_builtin_cjk_font.py` 用 Pillow 13.0.0 复位成功，六张表哈希与基线**逐字节一致**；`check_cjk_ui_font_charset.py` 确认 1021×6。
- `run_gate.py --fast` 5/5，50 套主机测试。

## T12 已回退（2026-12-13 17:1x）

`git revert -m 1 251ba4be`（回退提交 `7c512241`）。理由：

- T12 把每页必失败的 16 KB 推进表申请换成 256 码点窗口，确实让 `buildAdvanceTable: failed to allocate` 归零；
- 但合并后真机出现回归：`prewarm unavailable` 20/20、`MaxAlloc` 掉到 1,204 B、单页中位 4,138 ms（回退前同口径 503 ms / 0 失败 / MaxAlloc 15,860 B）。
- 根因（dev-3 分析）：advance 表每段被清空重填，每个窗口都新分配整张表并重开 SD；而改前 16 KB 申请总是失败，这条路径从未真正运行过，代价因此从未暴露。
- 修复方案（`fix/T12b-advance-heap-gate`，提交 6a23fb45）用「表饱和 + 堆水头 + 表查重」三道门替换，但审查指出水头闸门只按初始最大块估算一次、未计入每窗瞬时分配（两数组 3,584 B + merge 瞬时表），尚未通过。

结论：**先回到实测good的状态**（T9+T15，无 abort、预取可用、单页 503 ms 口径），T12b 作为独立变更继续评审与真机验证，验证通过再合。不再用「已知会变慢但更"干净"」的名义让主分支停在坏状态。

同时记录一条测量口径的教训：真机翻页脚本在"刷完固件→Home→开书→章节选择"这条链上不稳定，多次出现 0 样本；后续基准需要先"导航到同一页并固定"再计时，否则不同次测的是不同密度的页面。

## T12 / T12b 撤回（2026-12-13 17:4x）

结论：**不做**。主分支保持 `ae3309e7`（T9+T15+...，无 T12）。

依据：

1. **收益不成立**。T12 的目标是消掉每页一次 16,392 B 的推进表申请失败。但该失败是 `nothrow` + 返回 -1 的**已处理路径**，实际后果是退回逐字形读 advance——而回退后的固件实测单页中位 503 ms、无 abort、预取可用。日志里少一条 ERR 不等于用户能感知的改进。
2. **代价是真的**。T12 合入后真机 `prewarm unavailable` 20/20、`MaxAlloc` 1,204 B、中位 4,138 ms；根因是 advance 表每段清空重填、每窗新分配整表并重开 SD —— 而这条路径在 16 KB 申请失败时从未真正运行过。
3. **修复路线已经不收敛**。T12b 用三道闸门补齐，连续四轮审查各发现一个真问题（cap 语义、超报计数、水头只估一次、多样式 known 判定）。第四轮指出：`known()` 只要任一 style 命中就把码点从窗口剔除，其他 style 的 advance 表会被漏填。
4. **决策**：宁可接受日志里一条已知、已处理、后果可测的 ERR，也不要一条改动面横跨扫描/表/闸门、连续四轮仍有缺陷、且收益无法在设备上量化的路径。这与「不加抽象层、只做要求的」一致。

T12/T12b 的分支与提交保留在仓库里（`fix/T12-advance-chunks`、`fix/T12b-advance-heap-gate`），后续若换更大字号字库导致 16 KB 失败变成真实瓶颈，可从 `c173326f` 继续，但必须同时满足：review PASS + 真机 prewarm 恢复 + `MaxAlloc` 不低于 15,860 B。

## T20 真机对照（2026-12-13 18:0x，base f45e2421）

| 组 | 场景 | 改前 | 改后（15fc880d） |
|---|---|---|---|
| A | 未建缓存 section，连发 8 次 RIGHT，间隔 2 s | 3 次渲染 / 0 条完整 `total=` | 6 次渲染 / 2 条完整 `total=` |
| B | 间隔 6.5 s × 8 页 | 1 条样本 / 5,680 ms | 9 条样本 / 4,561 ms |

结论：B 组从“几乎拿不到样本”变成 9/9，中位下降 20%；A 组渲染次数翻倍但完整样本仍不足，剩余差距经 dev-4 定位为**SD 字体溢出路径单页约 4 s**——不在 T20 范围，另立 T21 处理。

## T21 SD 字体溢出路径的单页成本（先测量，不先改）

- 现象：`Overflow: loaded U+XXXX style 0 on demand (slot N/120)` 每字一条，单页可达数百字；改前 `Page render: prewarm=110ms bw_render=4112ms` 说明该路径下每字约 6–7 ms。
- 要求：先加**可测 instrumentation**（每页溢出命中数、每次 SD 读耗时分布、是否在 overflow 缓存命中），主分支先合测量；再用数据决定优化点。不做无数据支撑的结构改动（T12 的教训）。
- 完成标准：真机日志能直接读出“本页 overflow 命中 N 字 / 命中缓存 M 字 / 平均每字 X ms”；并给出一个 20 页样本的中位/最大。
- 依赖：T20 合入。改动文件：`lib/EpdFont/SdCardFont.cpp`（仅日志/计数）、`test/`。

## T20 合入后真机复测（2026-12-13 18:3x，master 6267d4d1）

| 场景 | 改前 | 改后 |
|---|---|---|
| 常规翻页（页已在缓存） | — | **510 / 531 ms**（`prewarm=334ms bw_render=130ms display=46ms`） |
| 未缓存 section，8 次 RIGHT（间隔 2 s）绘制次数 | 3 / 8 | **8 / 8** |
| 同上，完整 `total=` 样本 | 0 | 2 |
| 6.5 s × 8 页样本数 / 中位 | 1 条 / 5,680 ms | 9 条 / 4,561 ms |

结论：**每一次按键都能出画面了**（8/8，之前 3/8），这是用户感知变化的直接来源；完整样本仍只有 2 条，因为未建缓存 section 里每页仍要走 ~4 s 的 SD 字体溢出路——已开 T21 做测量。

## 翻页耗时的边界（2026-12-13 19:xx 测量收口）

真机 24 页（已合入 T20 后）：22 页 401–584 ms、2 页 2.2–2.3 s；`prewarm unavailable` 0 次、`overflow page` 0 次。典型页构成：`prewarm 250–380 ms + bw_render ≈130 ms + display ≈46 ms`。

`prewarm` 是 50–75% 的成本，而它是**每页全量重读**：`[SDCF] prewarm page: req≈109 resident=0 read=109 ms=300–370`。三个方向的结论（全部实测）：

| 方向 | 结果 |
|---|---|
| 降低保留门槛（`MINI_RETAIN_MIN_FREE_HEAP`） | 无效——`prewarmStyle` 全有或全无，缺一个字就整页重建；实测 resident 仍 0–2 |
| 简单无损压缩驻留（RLE / 位平面 / 空行空列裁剪） | 最多 1.16×/1.32×，压后 13.3–21.1 KB 仍装不进 12–20 KB 堆；脚本 `test/run_glyph_bitmap_compression_probe.py` 可重跑 |
| 环形缓存预算下限 / 顺序预填 | 前者安全化后是 no-op，后者从未执行（scan 被 reset） |

**唯一有效方向 = 增量填充**，dev-3 评估需要三处协同：位图降序 `memmove`（为新增字形腾位）、字形数组快照、区间重算；12–20 KB 堆下临时区容易 OOM，**失败表现是缺字而不是变慢**。因此不在本轮做，作为独立项目立项，前置条件：

1. 先建逐像素对比回归（改前/改后的页面位图哈希必须一致），保证"不会少字"可被判；
2. 先做 A/B 对照组（同一本书同一段 10 页），不接受单边数字；
3. 收益目标：第 2..N 页 `prewarm` 中位 −50%，单页 `total` ≤300 ms，首页不退化，`MaxAlloc` 不低于改前。

## 修正：只放开保留门槛不做增量，等于无效（2026-12-13 20:xx）

T23 的实测：把 `MINI_RETAIN_MIN_FREE_HEAP` 降下来、`keep=1` 生效、mini 不再被清之后，`resident` 最大也只有 47/109；而 `prewarmStyle` 要求**全量覆盖才复用**，缺一个码点就整页重建。所以"保留 + 放开门槛"这条路**在任何字号下都不产生收益**——它不是 8/10pt 能受益、12pt 不能，而是一律无效。

配合 T24 的实测（`test/run_glyph_bitmap_compression_probe.py`，round-trip 360/360）：

| 字号 | 整页 109 字形原样 | RLE 后 | 12 KB 堆 | 20 KB 堆 |
|---|---|---|---|---|
| 8pt | ≤12 KB | 负收益 | 可留 | 可留 |
| 10pt | ≤12 KB | 负收益 | 可留 | 可留 |
| 12pt | 装不进 | 13.6 KB | 不行 | 可留 |
| 16/22pt | 装不进 | 仍装不进 | 不行 | 不行 |

结论：**想少读，必须做增量填充（部分覆盖复用）**；压缩只是让 12pt 的整页驻留变得可能，单独做没有意义。增量填充的风险是三处协同（位图降序 memmove、字形数组快照、区间重算），失败表现是缺字。

## 下一轮项目的起点：增量填充的实现草图（dev-3，2026-12-13）

关键简化（消除了我原先担心的最大风险）：**位图只追加，不搬迁**。

1. 新增字形的位图直接 append 到现有 mini bitmap 区末尾，不重排已有偏移 → **不需要 memmove**，也不会因为搬 13–20 KB 而在 12–20 KB 堆上 OOM；
2. 字形数组同样尾部追加（已有条目索引不变）；
3. intervals 用一张临时 `(codepoint, glyphIdx)` 表重建——临时表大小按本页新增数而非整页计，可控；
4. 任一步失败（临时表分配、append 越界、读失败）→ **回退到现有的全量重建路径**，保证不会缺字。

仍需要先做的前置：逐像素回归（改前/改后的页面位图哈希一致）、A/B 对照组、`MaxAlloc` 不低于改前。RLE 仅在 12pt 让整页装得下时才有必要叠加。

## T27 结论（已合入 8ec2a0e0）：槽位模型保持“保序”

评审一度要求把 CCW 槽位模型改成反序（因为 `BaseTheme` 的 CCW y 是按 `screenHeight - hintHeight - positions[i]` 递减）。dev-3 改成反序后测试立刻在第 68 行的动作一致性断言上失败，回退并给出分析：

> `BaseTheme` 的 CCW y 递减是“把铺带移到另一条边”的坐标补偿；同时物理键的**逻辑 y 也镜像**，两个反转相互抵消，所以槽位与按键的**配对关系仍然保序**。反序模型描述的是坐标轴方向，不是配对关系。

因此合入版本采用：`slot` 定义为**硬件顺序里的槽位**（不是屏幕肉眼位置），横屏保序、竖屏倒置反序，并在代码注释中写明“这是几何、不是策略，测试不做镜像”；主题的像素铺排仍靠真机四种方向各看一次（见 docs 对应段落）。

## T25 修完待真机（246a7403）

五项按审阅意见修完：锁外计划 + try-lock + 锁内按持锁事实重评（不再 `peek` 看自己）；取消改为现场重采样；跨章先 suspend 保留水位；tick 新增 20/16 KiB 门槛（含 8 KiB 保留）；夹具直接跑 `planSectionPrefetch` / `runSectionPrefetchStep` 并新增“持锁仍启动”回归用例。门禁 6/6、52 套通过。真机 A/B 仍等串口权限。

## T26 归档（2026-12-14）：本轮不做增量预取

三轮尝试后结论：**在当前条件下无法建立可信的"不会少字"验证**，因此不动 `prewarmStyle`。

| 尝试 | 结果 |
|---|---|
| Python 合成帧基线 | 验证的是模拟器自身，生产漏字不会触发 → 已从仓库与门禁删除 |
| 真机截图 harness（字节框架 + generation 高水位 + busy 报错） | 三轮返工后仍有一个缺陷：`严格大于` 用的是整批日志的全局最高代号，未逐行绑定，旧行仍可冒充本轮（reviewer 有离线复现） |
| 编真实 `SdCardFont.cpp` + 真实 `.cpfont` fixture | 未做；这是另一条可行的路，但需搭 shims，成本大于本轮收益 |

代价与收益对比：收益约 300 ms/页（400–584 ms → 理论 ≤300 ms）；代价是可能**静默少字**，且验证装置本身比改动更复杂。当其观测装置需要三轮返工仍不能完全可信时，不做是正确选择。

保留物：分支 `perf/T26-incremental-prewarm`（工具 + 离线用例）；真正的两条验证路线与成本已记录在上一节。若将来重启，先修完"逐行绑定 generation"这一个点，再谈改动。

## T25 停机结论（2026-12-14）：预建在密集中文 section 上无效，不合入

真机 A/B（未缓存 + 字形密集 section，24 次翻页，6.5 s 间隔）：

```
完整渲染 14/24   [SCT] 6 条   prewarm unavailable 17 次
total 中位 4.3 s   MinFree 1344 B   MaxAlloc 3828 B   abort 1 次
```

机制（dev-4 三句，已核）：

1. **堆预算上不成立**：密集中文 section 构建期间只剩 `Free 1,344–4,032 B / MaxAlloc 756–3,828 B`，而一个预建上下文要 20–30 KiB；40/18 KiB 的启动门槛永远达不到，预建要么不启动，要么启动即触发低堆 Suspend。
2. **即使成功也只把成本提前**：构建成本不在"何时做"，而在"同时存在两份占堆"——当前页渲染的 26–38 KiB 连续块 vs 构建上下文的词向量/HTML 缓冲。加一份只会更早撞 `bad_alloc`。
3. **突破口是分配本身**：必须先降低单份布局上下文（词向量/字形）的瞬时峰值，否则任何后台预取/提前构建都只是把同一个 OOM 点换个时间。

分支 `feat/T25-section-prefetch`（末端 `bce2e1cd`）保留不删，待"单份上下文峰值"降到足以共存时再评。

## 崩溃点是被逐层挖出来的（2026-12-14 夜间实测链）

同一本密集中文、24 页连续翻页，每修一层就露出下一层。逐次真机实测：

| # | 崩点（addr2line 实解） | 触发条件 | 处理 |
|---|---|---|---|
| 1 | `ParsedText.cpp:620` 逐词 `std::string` | `MinFree 7716` | T15 已修并合入 |
| 2 | `ParsedText.cpp:411` 六个 token vector 同时扩容 | `MaxAlloc 3828` | T28 加准入（待合） |
| 3 | `ParsedText.cpp:162` CJK 断行点 vector | `MaxAlloc 884` | T28 改零分配（待合） |
| 4 | `SdCardFont::prewarmStyle` → 存储层 | `MaxAlloc 884` | T30 加 4 KiB 准入（待合） |
| 5 | `Section::loadPage → PageLine::deserialize → makeUnique<uint8_t[]>` | `MaxAlloc 628` | **T31 待做** |

结论：逐个 `nothrow` 化是打地鼠。系统性问题：**项目禁用异常，而标准容器/`make_unique` 的分配失败会抛 → `std::terminate` → abort**。真正的解法是全局 `operator new` 拦截 + 预留安全区 + 在安全点释放可重建缓存（T31），否则永远有第六、第七处。

## T28 仍待收口的三个阻断（2026-12-14，reviewer 实测）

1. `ParsedText.cpp:305-312`：arena 准入用旧 `capacity × 2`，未覆盖 `size + 新增字节 + NUL`。实测 capacity=2 写入 200 B、Largest=64 时守卫按 4 B 放行，实际 `insert` 要 202 B → `bad_alloc`。`pushToken` 走 `pushWord`，同漏判。
2. `ParsedText.cpp:985-1024`：`hyphenateWordAtIndex` 直接 `replaceWord` 并向 arena/六向量插入，**不走准入**；宽词 fallback 在普通断词排版下也会触发。
3. `ParsedText.cpp:159-177`：64 个断点上限在**健康堆也吞断点**（200 B 缓冲可装 66 个三字节汉字 / 65 个断点）。应按 `MAX_WORD_SIZE` 定容（例 256 项 = 512 B 栈），超限才退化。

结论：T28 的准入覆盖面还不够，需与 T31（全局 OOM 安全网）一起收口后再上机验。

## 2026-12-14 收口：崩溃硬化的现状与建议

**已完成并合入**：`ParsedText.cpp:620` 的逐词 `std::string`（T15）——真机上那一处不再崩。

**已修但未合**（reviewer 有未解决的阻断）：
- T28（`a2ae7844`）：token 六向量 + arena + CJK 断点准入；遗留三处算术/覆盖问题（arena 按 `capacity×2` 而非 `size+bytes+1`；`hyphenateWordAtIndex` 绕过准入；64 断点上限在健康堆也吞断点）。
- T30（`8a808266`）：prewarm 入口 4 KiB 准入（884/456 现场直接返回 `PREWARM_FAILED`，走 overflow）。
- T25（`bce2e1cd`）：空闲预建；在密集 section 上无效（上下文本身 20–30 KiB 装不下）。

**已备好但未接线**：T31（`4ee42671`，单个提交，仅模块+主机测试）——`OomSafeNet` 纯模块 + 主机测试（预留区、单次回收、临界区深度、双释保护、二次失败返回 nullptr），**未覆盖全局 `operator new`、无调用点**。接线前置：tier2 回收回调注册、五条临界区标记（`HalFile` 内缓存、SPI 事务边界、`Section` 读文件段、prewarm 整段、activity 层回调）、端到端故障注入。

**真机实测崩点链**（同一本密集中文，24 页，设备最低到 `MaxAlloc 628 B`）：
`ParsedText:620` → `:411` → `:162` → `SdCardFont::prewarmStyle` → `Section::loadPage/PageLine::deserialize`。

**结论**：不是单点 bug，而是中文密排 + 12pt + SD 字体的瞬时峰值超过可用堆。建议下一轮优先做**降峰值**的产品级方案（密集中文页自动降字号 / 单段字数上限 / 低内存显式提示），而不是继续在分配层逐个打补丁。

## 崩点 #6（T28+T30 合并后实测，2026-12-14）

```
Section::loadPage → PageLine::deserialize → make_unique<uint8_t[]>
MinFree 1048 / MaxAlloc 2548   → abort 1 次 / 24 页
```

T28（`1ffeed68`）+ T30（`8a808266`）合并后仍在第 6 处崩，`[PTX]` 守卫未触发（说明布局层准入已够用），崩点在页反序列化的缓冲区分配。这一类只有 T31 的全局 OOM 安全网能兜住。

## 首次 24 页无 abort（2026-12-14，T28+T30+T31 三合一实测）

```
abort=0   [OOM]=766   [PTX]=5   renders=19/24   median=4113ms
prewarm_fail=24/24   MinFree 988 / MaxAlloc 1780
```

**但这不是干净胜利**，两条必须修：

1. **回收全是空转**：`alloc failed: request=32314 maxAlloc=23540 free=26824` → `reclaim tier2 path=glyphs free=26824/26824`（前后一个字节没变）。清缓存救不了“请求 32 KB、最大块 23.5 KB”这件事。
2. **靠 `operator new` 返回 nullptr 才没崩**：违反 C++ 契约（`vector`/`string` 拿到空缓冲即 UB）。今天 24 页没崩，不代表所有路径都检查了返回值。

修正方向（已派）：回收“无进展即停”+ 一页一行汇总日志；全局 `new` 恢复标准语义（回收无效即 terminate），改把**已知热路径调用点**（`PageLine::deserialize` 的 `make_unique<uint8_t[]>` 等）改成 nothrow + 空值优雅处理。

## 开机内存账本（2026-12-14 真机实测，`f8b5ba29`）

| 步骤 | Δ free | 累计剩余 | 说明 |
|---|---:|---:|---|
| system-begin | — | 218,972 | 基础 |
| storage-before/after | −356 | 218,616 | |
| stores-loaded | −10,844 | 207,772 | RECENT_BOOKS 等 |
| opds-loaded + theme | −300 | 207,472 | |
| disp-begin | −49,264 | 158,208 | framebuffer 48,000（必需） |
| activity-manager-begin | −9,080 | 149,080 | 待查 |
| after-display-fonts | −38,152 | 110,928 | **最大可动目标** |
| setup-end | −1,992 | 108,936 | |

结论：`setup()` 共吃 98.5 KB；其中 framebuffer 48 KB 是必需基线，**字体加载 38 KB + 商店数据 10.8 KB + activity-manager 9 KB 是可动目标**。`max=114,676` 在字体加载后降为 `98,292`，说明开机阶段堆仍充裕，`maxAlloc` 塌到百字节级发生在阅读期。
## 重启 T26 前的验证前置：真正能验证增量预取的两条路（2026-12-14，dev-1）

上一轮用 Python 写了一个「按固件规则合成帧缓冲」的模拟器当回归基线，被正确打回：它验证的是模拟器自己，`SdCardFont`/`prewarmStyle`/真实 framebuffer 一行都没跑，生产代码漏字不会让它失败。**不要再写第二个模拟器。**

能验证增量预取（部分覆盖复用）的只有下面两条路，选一条或两条都做，按性价比排序：

### A. 主机侧：编译真实 `SdCardFont.cpp` + shims + 真实 `.cpfont`（推荐，可进 CI）

- 编译对象就是 `lib/EpdFont/SdCardFont.cpp` 本体，不复制逻辑。需要的 shims：`HalStorage`（`openFileForRead` 返回一个把文件读进内存的 `HalFile`：`seekSet`/`read`/`close`）、`Logging`（宏空实现）、`millis()`（可递增假时钟）、`Storage` 单例宏。`test/support/host_stubs/` 已有 `HalStorage.h`/`Logging.h` 骨架，需要补一个可读的 `HalFile`。
- fixture：真实 `.cpfont`。仓库 `.gitignore` 当前全局排除 `*.cpfont`，要么在 `.gitignore` 里给 `test/` 开一条例外，要么把 fixture 以十六进制/压缩形式放进 JSON（T24 的 `test/run_glyph_bitmap_compression_probe.py` 已经会现场生成，可直接复用生成命令）。
- 断言（这才是真正的等价性证明）：
  1. 连续 N 页（第 1 页全量 → 第 2..N 页增量）后，`miniGlyphs[]`（width/height/advance/dataLength 与逐字节 bitmap）、`miniIntervals[]`（first/last/offset）、`miniBitmapUsed` 与「每页都走全量重建」的结果**逐字节相同**；
  2. 用 shim 计数 `read()` 次数：增量页的字节数必须显著低于全量（第一页不得变差）；
  3. 故障注入：把 `seekSet`/`read` 的某次调用改为失败，断言回退到全量重建且结果仍与全量一致（不缺字）；
  4. 缺字页（含字体不覆盖的码点）与空白字形（`dataLength==0`）各一组。
- 成本：一份 `HalFile` shim + `.cpfont` 入库策略，约半天；局限：不经过 `GfxRenderer`/framebuffer，测的是「喂给渲染器的数据」而不是像素。

### B. 真机侧：截图比对 + A/B 计时（必须做一次，不能替代 A）

- `test/run_sd_font_pixel_regression.py`：复位→开书→逐页 `CMD:INPUT:RIGHT:TAP`→`CMD:SCREENSHOT` 取真实 framebuffer 逐字节→sha256 → `test/sd_font_pixel_fixture.json`。串口分帧逻辑由 `test/run_serial_frame_framing_test.py` 离线验证（marker 保留、按长度读、只消费新行）。
- 成本：每页 48 KB × 10（约 4.2 s/页 @115200）+ 烧写；依赖设备权限（USB 重枚举后 `/dev/ttyACM0` 会回到 `root:uucp 660`）、设备上必须是 `device_test`（`default` 构建没有 `ENABLE_SERIAL_INPUT_TEST`，`CMD:` 全部无响应）。
- 局限：只能覆盖一本书的一段页、依赖当时的字号/主题/设置；真机 A/B 的 prewarm/total 中位数受其他 worker 同时构建影响，须独占跑。

### 结论

先做 A（能用 CI 盯住「增量结果 == 全量结果」和「读数变少」），再用 B 做一次真机像素确认与 A/B 计时。只有 B 能证明像素，只有 A 能证明「每页数据都正确」且能在合并前每次重跑。

## OOM 硬化收口（2026-12-14，master `02863c3a`，gate 6/6）

合并内容：分块 `WordArena`（2 KiB 块、raw heap、不跨块）、UI 面按界面释放 + 滞回（只进阅读器释放一次、退阅读器恢复一次、`free<40960` 不恢复）、字宽表三档缩容常驻、TLS 头寸门禁（`free>=34000 && maxAlloc>=21492`）、`[HEAP]/[MEM]/[BUILD]` 遥测。

真机 24 页同一本书（`final24.py`）：

| 轮次 | abort | 渲染 | 中位 | MinFree | MaxAlloc_min | reclaims |
|---|---|---:|---:|---:|---:|---:|
| `t28t30`（起点） | 1 | 8/24 | 4131ms | 1048 | 2548 | 0 |
| `arena` | 1 | 15/24 | 3549ms | 1236 | 1140 | 142 |
| `linear` | 0 | 23/24 | 1841ms | 2852 | 2036 | 18 |
| `mem5` | 0 | 22/24 | 4328ms | 740 | 1268 | 22 |
| `build2` | 0 | 23/24 | 3319ms | 1460 | 2036 | 20 |
| `build3` | 0 | 18/24 | 4840ms | 940 | 756 | 17 |

关键发现（都由脚本/设备逐档输出）：`parsedText=71970` 是旧计数器的累计值，不是常驻；`pageBytes` 仅 79~2161 B，页对象不是元凶；`[BUILD]` 显示首节首页一次性 27~35 KB（字形/advance/预热），后续页 free 有涨有落（页已释放）。

剩余未解：`prewarm_fail` 每轮 17~24，渲染页数 18~23/24，中位 3.3~4.8s 波动；`glyphs`/`prewarm` 两项遥测仍为 `?`（无可靠口径，未编造）。

## 后续两轮（2026-12-14，master `a4547b9b`，gate 6/6）

- `7a3f9f24`：撤销 24 KiB word-arena 分节预算（前提是假计数器，且会让增量构建失败）。
- `a4547b9b`：`EpubReaderActivity` 的构建失败路径原先在 `FrameBufferLoan` 存活期间调用 `showBuildError()`（`clearScreen` + `drawPopup`），真机表现为 `Store access fault` panic。现把 loan 收窄到 `buildSomeMore` 调用本身，失败分支先释放 loan 再画错误弹窗。
- 真机 `loanfix`：`abort=0`，Guru 0，渲染 20/24，中位 4721ms；`loanfix2` 仍出现 1 次内存 abort（`MinFree 640 / MaxAlloc_min 1140`）。目前多轮里约 5/7 无 abort，尚未稳定 24/24。

## prewarm 头寸门禁（2026-12-14，master `b89da39b`，gate 6/6）

- 9a1295fd：删掉固定 4 KiB 门禁 `PREWARM_MIN_HEAP_BYTES`，改为按页字形数算实际需求 `need = cpCount*12 + 128`（mappings 8 B/项 + readOrder 4 B/项）。实测 prewarm 峰值单次 ≈1.1 KB mappings / ≈1.5 KB merge，没有任何一处真需要 4 KB。
- 真机 `pw2`：`abort=0`，`prewarm_fail` 20，失败全部变成"真实不够"：`need=1340..1700 maxAlloc=628..1268`（此前是 need=4096 vs maxAlloc 1140~3188，几乎必挂）。渲染 18/24，中位 4419ms，`MinFree 220 / MaxAlloc_min 276`。
- 仍未解决：`maxAlloc` 常在 0.6~1.3 KB，prewarm 需要 ~1.4 KB，差额约 300~700 B；`MaxAlloc_min` 只有 276 B 时仍会 abort（本轮未出现）。

## prewarm 分块（2026-12-14，master，gate 6/6）

- 393e19bc + d1e09a88：`SmallChunkArray<T,512>`（512 B 块、随机访问迭代器、`std::sort` 可用）；`prewarmStyle` 的 `mappings`/`readOrder` 改用它，删掉 18 处手动 `delete[]`，头寸 `need` 从 4 KiB 固定门禁 → 计算值 → 真实 `512+64=576`。
- 真机 `pw3`：`prewarm_fail` 20 → **9**（分块生效），但 `abort=1`、`OOM_reclaim=3319`、`renders=10/24`、`MinFree 172 / MaxAlloc_min 84`。崩点：`request=315 maxAlloc=4 free=404`，堆已见底。
- 未接：`mergeIntoAdvanceTable` 的 1.5 KB 扁平临时数组流式重写（失败时静默放弃合并，需补）；主机缺 prewarm 逐项对拍。
- 结论：分块把 prewarm 的入口门槛降下来了，但**每页总需求未降**，跑长段后堆仍然见底（404 B）。下一步不是继续降单次请求，而是降每页总峰值。

## 上游同修（2026-12-14，master，gate 6/6）

- 上游 `crosspoint-reader/crosspoint-reader` 已 fetch 到 `upstream/master` / `upstream/develop`（develop 领先 175 提交）。
- 已合入：`5d18bee7`（BiDi workspace 首次使用分配，064be819）、`f7716534`（去掉书签缓存固定 reserve，b4e7f4e8）。
- 跳过：`70b3b1a3`（reduce font download heap，10 文件/8 个 UU，冲突过大）。
- 待做：`4663d177`（共享 SD 字体 interval 表——上游用 LXGWWenKai 4000 intervals × 12 B = 48 KB/份 × 3 个 UI 字号说明 CJK SD 字体会把 X4 撑爆；我们当前 NotoSansSC 只有 84 intervals 所以没暴露）。
- 真机 `up1`/`up2`：`abort=0` ×2，渲染 22/24 与 21/24，中位 4588 / 4025ms，`prewarm_fail` 25 / 19，`MinFree` 208 / 160，`MaxAlloc_min` 756 / 308。

## 上游 4663d177 共享 interval 表（2026-12-14，master，gate 6/6）

- 9f6f55e7：`lib/EpdFont/SharedIntervals.{h,cpp}`，16 槽静态表，按 kind+count+entryBytes+memcmp 内容匹配，acquire/release 引用计数；主机 5 用例 `SHARED_INTERVALS_OK`（含同字节不同 kind 不合并的反证）。
- 5c8972bd：接线——bmpIntervals/fullIntervals 载入走 staging + acquire，`freeStyleAll` 改为 release+置空（唯一释放路径），`clearCache` 不碰 interval。已知代价：staging 会多一份同尺寸临时缓冲（首次加载峰值未降）。
- 真机 `si1`：`abort=0`，渲染 21/24，中位 4419ms，`prewarm_fail` 24，`MinFree 256 / MaxAlloc_min 1524`。
- 未做：`clearCache`/卸载的主机用例（缺 SdCardFont 夹具）；staging 峰值可改为 acquire 接管缓冲（未做）。

## 512 B 全路径 + 首个 24/24（2026-12-14，master `deb72221`，gate 6/6）

- `0c349c52`：`buildAdvanceTable` 的 staging 改用 `SmallChunkArray<AdvanceEntry,512>`，`mergeIntoAdvanceTable` 改为块链参数，最大单次请求 ~1 KB → 512 B。
- `08cce15f`：`mappings` → `SmallChunkArray<CpIdx,512>`（`std::sort` 用迭代器）；`advanceTable_[MAX_STYLES]` 类型改为 `SmallChunkArray<AdvanceEntry,512>`，`mergeIntoAdvanceTable` 写新块链后 move 替换，`advanceTableLookup`/`hasAdvanceTable`/`getAdvance` 同步，`clearPersistentCache` 用 `reset()`；`SmallChunkArray` 增加 `reset` 与移动语义。
- 真机 `stg1`：**`abort=0`、`renders=24/24`（首次全画完）**、中位 4465ms、`prewarm_fail 25`、`MinFree 272 / MaxAlloc_min 1268`。
- 真机 `stg2`：`abort=1`、`renders=12/24`；崩点回到 `Page::deserialize → shared_ptr<TextBlock>` 控制块（`request=128 maxAlloc=84 free=644 depth=2`）。
- 结果仍不稳定：同样固件两次一成一败；下一步是让 `TextBlock` 进页 arena（`Page::deserialize` 除 arena 块外零堆分配）。

## 未完成：PageLine 的 shared_ptr<TextBlock> 控制块（2026-12-14 停在此处）

现状：`stg1` 24/24 无 abort，`stg2` 因 `request=128 maxAlloc=84 free=644 depth=2`（`PageLine::deserialize` 的 `shared_ptr<TextBlock>` 控制块）abort。dev-3 的上下文预算耗尽，未改代码；分支仍在 `08cce15f`。

两条可选路径（下次从这里接）：
1. **小改动（推荐先试）**：`PageLine::deserialize` 用 `std::allocate_shared<TextBlock>(ArenaAlloc, arena)` —— 控制块与对象都走 `PageElementArena::take`，需要把 `TextBlock::deserialize` 拆成“构造由分配器做 + 填字段”两步；构建侧 `make_shared` 暂时不动。
2. **彻底改动**：`PageLine` 改持 `TextBlock*`（非拥有），`TextBlock` 对象进 arena，`processLine` 回调签名从 `shared_ptr<TextBlock>` 改成指针/引用，需要同时改 `ParsedText` / `ChapterHtmlSlimParser` / `TextSettingsPreview` 等 5 处；`arena == nullptr` 回退用 `new (std::nothrow) TextBlock`。

## TextBlock 进页 arena（2026-12-14，master `1a726c02`，gate 6/6）

我接手实现（dev-3 预算耗尽）：`TextBlock::deserializeInto(file, TextBlock&)` + `TextBlock::constructIn(void*)`，`PageLine::deserialize` 把 TextBlock 放进 `PageElementArena` 并用 `PageLine(const TextBlock*, x, y)` 非拥有构造（析构时 `blockInArena` 负责调 `~TextBlock()`）；`getBlock()` 返回 `const TextBlock*`。

真机 `tb1`：`abort=1`、渲染 8/24，崩点已不再是 128 B 控制块，而是 `ParsedText.cpp:214/220/710`（`measureWordWidth` 的 `std::string` 分配）：`request=816 maxAlloc=660 free=4704`。

## dev-3 续单成功 + [PEAK] 定位 layout（2026-12-14）

- 上下文压缩后 dev-3 可继续：`3b2b44b4`（SharedIntervals 主机用例 + 接线契约检查）、`e25c7afa`（补 layout/bitmap/display 三点）。
- 真机 `peak2`：`abort=0`，渲染 13/24，中位 3899ms，`prewarm_fail 21`，`MinFree 1368 / MaxAlloc_min 1012`。
- `[PEAK]` 完整链路（page 1）：`enter 36,532 → prewarm 44,652 → layout 25,272 → bitmap 25,272 → display 25,272 → exit 25,272`。
  **layout 一步吃掉 19.4 KB，且页结束后不返还（exit == layout）**；bitmap/display 不占增量。

## wordWidths 分块 + 注册表瘦身 + 门禁统一（2026-12-14，master，gate 6/6）

- `813cc85e`（dev-2）：`SmallChunkArray::insert/canAppendOne`；`wordWidths` → `SmallChunkArray<uint16_t,512>`，五个函数签名同步，假设 guard 改 `canAppendOne + heapAllowsGrowth(512)`。
- `a99e6f09`（dev-4）：注册表瘦身——`SdCardFontFileInfo` 存文件名 `unique_ptr<char[]>` + 家族 root，`filePath()` 现场拼 160 B 缓冲；68 家族×5 文件常驻 22,952 → 17,766 B（省 5,186 B）。
- `2693fdcf`（dev-4）：FontDownload 两处 32 KiB/21 KiB 门槛统一到 `NetHeadroom` 34000/21492，含反证测试。
- 真机 `ww1`：`abort=1`、渲染 15/24、中位 4345ms、`prewarm_fail 16`、`MinFree 1336 / MaxAlloc_min 1524`。崩点：`request=580 maxAlloc=564 free=4348`，`ParsedText.cpp:337`（六个 token 向量仍是 `std::vector` / `vector<bool>` 倍增）。已派 dev-2 把这六个也换 `SmallChunkArray`。
- `[PEAK]` 观察：`layout` 后 free 从 24,852 → 22,176 → 21,604 → 19,956 → 18,168（每页约 −1~2 KB，不返还）。

## token 向量分块（2026-12-14，master，gate 6/6）

- `0a8aa28c`（dev-2）：六个 token 向量（wordOffsets/wordLengths/wordStyles/三个 bool 数组）改 `SmallChunkArray<T,512>`。
- 真机 `tok1`：`abort=0`、`renders=8/24`、中位 3950ms、`prewarm_fail 7`、`MinFree 6460 / MaxAlloc_min 2036`（堆明显好转）。
- 新阻塞不是崩：`[EHP] Couldn't allocate memory for buffer`（`ChapterHtmlSlimParser.cpp:1412` `XML_GetBuffer` 返回 null，buffer 1024，当时 maxAlloc=2036）→ 构建失败重复重试。已派 dev-3 做缓冲降级重试（1024→512→256）+ 对拍。

## parse buffer 降级（2026-12-14，master，gate 6/6）

- `7024ebf8`（dev-3）：`parseStep` 里 `XML_GetBuffer` 失败时 512/256 降档重试，成功继续，全失败才 Error；一节只打一行 fallback 日志。
- 真机 `fb1`：`Failed during incremental section build` 从反复出现 → **0 次**；`abort=1`、渲染 10/24、中位 4131ms、`prewarm_fail 10`、`MinFree 2044 / MaxAlloc_min 1972`。
- 新崩点：`std::vector<size_t> lineBreakIndices`（`ParsedText.cpp:672/679`）扩容要 688 B vs `maxAlloc=564`。已派 dev-2 扫 `ParsedText` 剩余 `std::vector`。

## ParsedText 布局向量扫尾（2026-12-14，master，gate 6/6）

- `4500464e`（dev-2）：`ParsedText` 布局路径向量扫到 512 B 块链 + 受控 reserve；新增 `run_parsed_text_hotpath_vector_test.py`、`run_parsed_text_layout_budget_test.py`。
- 真机 `sw1`：`abort=1`、渲染 9/24、中位 3785ms、`prewarm_fail 9`、`MinFree 1320 / MaxAlloc_min 2164`。
- 新崩点：`request=2928 maxAlloc=2548 free=9496`，`ChapterHtmlSlimParser.cpp:245 → :291`（`startNewTextBlock` / `addWord`），剩下三个扁平 scratch 向量：`reorderedWordsScratch`(vector<string>)、`reorderedStylesScratch`、`visualOrderScratch`（`ParsedText.h:60-67`）。已派 dev-2 连同 `TextBlock` 构造边界一起改。

## ParsedText 对象体积 + 行 scratch 块链（2026-12-14，master，gate 6/6）

- `6f4d79e1`（dev-2）：行 scratch 与 `TextBlock` 分块构造；并找到 2928 B 请求的真因——`sizeof(ParsedText)` 里内联的 block 表，改为间接存储后 2928 → **420 B**。
- 真机 `sz1`：`abort=1`、**渲染 20/24、中位 1881ms（当前最快）**、`prewarm_fail 9`、`MinFree 2764 / MaxAlloc_min 1012`。
- 新崩点：`request=1056 maxAlloc=1012`，`std::__new_allocator<std::pair<int, FootnoteEntry>>` → `ChapterHtmlSlimParser.h:102 pendingFootnotes`（`FootnoteEntry` 128 B POD）。已派 dev-3 扫 `ChapterHtmlSlimParser`/`Page`/`Section`/`TextBlock` 里剩余扁平容器。

## 脚注容器块链（2026-12-14，master，gate 6/6）

- `6c58b400`（dev-3）：`pendingFootnotes`、`Page::footnotes`、`EpubReaderActivity::currentPageFootnotes` 改 `SmallChunkArray<...,512>`（push 失败记日志丢条目，不 abort）；`EpubReaderFootnotesActivity` 参数同步。
- 真机两轮：`fc1` `abort=0` 17/24 中位 3660ms；`fc2` `abort=0` **23/24 中位 1878ms**，`MinFree 724 / MaxAlloc_min 2036`。
- dev-3 的剩余清单里最危险项：`anchorData`（`vector<pair<string,uint16_t>>`，每章常驻、每项一次堆分配）——已派它改成块链 + 字符 arena 或单块文本 arena + 偏移表。

## anchorData 块链（2026-12-14，master，gate 6/6）

- `2352a076`（dev-3）：新增 `AnchorTable`（`WordArena` 文本块链 + `SmallChunkArray<Entry,512>` 偏移表），`ChapterHtmlSlimParser` 的 `anchorData`/`getAnchors()` 改类型，3 处 push 改 add + 日志；`Section::findAnchorDuringBuild` 与写盘循环改索引访问；主机 `ANCHOR_TABLE_OK`（400 锚点逐字节对拍）。
- 真机 `an1`：`abort=1`、渲染 12/24、中位 3867ms、`MinFree 1052 / MaxAlloc_min 1012`。
- 新崩点：`request=128 maxAlloc=76 free=1208 depth=2`，`Page.cpp:79`（`PageImage::deserialize` 的 `shared_ptr<ImageBlock>` 控制块）——与当初 `PageLine` 同型。已派 dev-2 照搬 TextBlock 的 arena 做法。

## ImageBlock 进 arena（2026-12-14，master，gate 6/6）

- `f9e311fc`（dev-2）：`ImageBlock` 反序列化改走页 arena，构建路径的 `shared_ptr` 包装去掉；主机 `run_page_image_arena_test.py`。
- 真机 `im1`：`abort=1`、渲染 7/24、`MinFree 1740 / MaxAlloc_min 1012`。
- 新崩点：`request=80 maxAlloc=76`，`std::_Sp_counted_ptr_inplace<TextBlock>` —— **构建路径**的 `ParsedText.cpp` `make_shared<TextBlock>`（两处）。已派 dev-2 把 `processLine` 回调整链改成 `unique_ptr<TextBlock>`，彻底去掉 `shared_ptr<TextBlock>`。

## TextBlock 全链路去 shared_ptr（2026-12-14，master，gate 6/6）

- `a71b2426`（dev-2）：`processLine`/`PageLine`/`TextSettingsPreview` 改用 `unique_ptr<TextBlock>`，全仓库 `shared_ptr<TextBlock>` 归零。
- 真机 `uq1`：`abort=0`、渲染 23/24、中位 3667ms、`MinFree 1632 / MaxAlloc_min 2804`；`uq2`：`abort=1`。
- 新崩点：`request=128 maxAlloc=116`，`ParsedText.cpp:1463 → ChapterHtmlSlimParser.cpp:1542`；根因是 `extractLine` 里 soft-hyphen 分支的每词 `std::string cleaned(word)`。已派 dev-2 改栈缓冲 + 清剩余热路径 `std::string`。

## 每词 string 清掉后：连续三轮无 abort（2026-12-14，master，gate 6/6）

- `6ddf0fad`（dev-2）：`extractLine` 的 soft-hyphen 分支改栈缓冲，热路径不再每词 `std::string`。
- 真机连续三轮 `abort=0`：`sh1` 13/24 中位 4580ms、`sh2` 11/24 中位 4081ms、`sh3` 18/24 中位 4508ms；`MinFree 1320~1520 / MaxAlloc_min 628~1780`。
- 瓶颈已从内存转为速度：`Page render: prewarm=112ms bw_render=4547ms display=46ms`，且每页 `[ERS] SD font prewarm unavailable`；`[SDCF] overflow page ... misses=224 reads=220 seek_ms=2085`——每页 220 次 SD 读。已派 dev-3 查 `endScanAndPrewarm` 返回 false 的原因并修 prewarm/overflow 策略。

## prewarm 失败原因可视化 + 复用 codepoints 缓冲（2026-12-14，master，gate 6/6）

- `8acc8576`（dev-3）：`endScanAndPrewarm` 每页打 `[PW] scan end result/reason(ok|no-font|prewarm-failed|cancel|empty-scan)/glyphs/maxAlloc`；`SdCardFont::prewarm(const char*)` 的每页 ~1 KB codepoints 缓冲改为复用 `advanceScratch_`。
- 真机 `pr1`：`abort=0`、**中位 1872ms（当前最快）**、渲染 12/24、`prewarm_fail 5`、`MinFree 316 / MaxAlloc_min 1524`；`overflow` 统计从 220 reads/2085ms seek 降到 11~17 reads/7~14ms seek；快页 52~99ms、慢页 1.6~3.6s。
- 新发现：**24 页中 20 页 `reason=empty-scan glyphs=0`**——扫描阶段没采到码点，prewarm 直接不做。已派 dev-3 查原因（命中缓存不再登记 / 开关未开 / 时序错）。

## scan 归因打点（2026-12-14，master，gate 6/6）

- `b743883d`（dev-3）：查清扫描期 `renderText` 只登记不绘制（`GfxRenderer.cpp:1346`），`recordText` 按字体分流到 `sdScan_`/`scanGroups_`；`[PW] scan end` 增加 `toSd/toGroups`。
- 真机 `sc1`：empty-scan 页 `toSd=0 toGroups=0`（**根本没有文本流经扫描**）；`prewarm-failed` 页 `toSd=194~196 glyphs=108~136`（登记了但 prewarm 失败）。
- `abort=1`、渲染 13/24、中位 4447ms、`MinFree 1288 / MaxAlloc_min 1076`；崩点 `request=128 maxAlloc=108 depth=2` = `Page::elements`（`std::vector<PageElement*>`，32 指针）扩容。已派 dev-2 改 `SmallChunkArray<PageElement*,512>`。

## Page::elements 分块（2026-12-14，master，gate 6/6）

- `d1c113b9`（dev-2）：`Page::elements` → `SmallChunkArray<PageElement*,512>`，带 reserve 与 emplace 失败清理。
- 真机 `el1` `abort=0` 13/24 中位 4520ms；`el2` `abort=0` 17/24 中位 4761ms、`MaxAlloc_min 164`。
- 真瓶颈：`prewarm` 每页 `reason=prewarm-failed glyphs≈130 toSd≈200`，且**日志里没有 `[PW] fail reason` 行**（走了未打日志的早退分支）。溢出缓存呈两极：快页 `reads=18 seek_ms=14`（bw_render ~0.1s）、慢页 `reads=213 seek_ms=1820`（bw_render 3.7~4.8s）。已派 dev-3 给 `prewarm()` 所有早退分支加 reason 日志并修掉真原因。

## prewarm 静默早退的真因（2026-12-14，master，gate 6/6）

- `e0921bcd`（dev-3）：`prewarm(uint32_t*)` 的 `styleResult < 0` 早退补 `[PW] prewarm exit reason=style-failed`；参数校验补 `[PW] exit reason=args`（此前失败日志在 `[SDCF]` 前缀下，按 `[PW] fail` 搜不到）。
- 真机 `ex1`：`abort=0`、渲染 17/24、中位 4558ms、`MinFree 2308 / MaxAlloc_min 1588`。
- 真因：`[SDCF] Failed to allocate mini bitmap (32270 / 37758 / 39123 bytes) for style 0`——**prewarm 需要一块 32~39 KB 连续 mini bitmap，而 maxAlloc 只有 5.3 KB**（`free` 有 17~37 KB，纯碎片问题）。另有 `Failed to allocate mapping array`。已派 dev-3 分块或分批预载。

## mini bitmap 分块被阻（2026-12-14，待续）

dev-3 未改代码，给出真实代价：mini bitmap 在 `FontDecompressor.cpp:149` 被当扁平指针消费（`&fontData->bitmap[glyph->dataOffset]`），分块必须同时给 `EpdFontData` 加 `bitmapAt` 访问器（渲染热路径接口改动 + 回放对拍）；分批预载绕不过该寻址模型。

已派两步走：①先引入 `bitmapAt` 访问器（实现仍是 `bitmap + offset`，零行为变化）+ 改所有消费点 + 回放对拍；②底层换 `SmallChunkArray<uint8_t,2048>`，单次分配 ≤2 KB。要求它先列出"必须连续指针"的消费点（一次性 memcpy/传驱动），这类点是第二步成立的关键。

## bitmap 访问器（第一步）（2026-12-14，master，gate 6/6）

- `d6b6fcda`（dev-3）：`EpdFontData` 新增 `bitmapAt` 函数指针 + `glyphBitmap()` 访问器（未装 resolver 时等价 `bitmap + offset`）；`GfxRenderer.cpp:263`、`FontDecompressor.cpp:149` 两个单字形消费点改走访问器；`FontDecompressor.cpp:78`（压缩组整块 inflate 源）确认仅内置压缩字体使用、与 SD 位图块链无关，保持原样并列入清单。主机 `BITMAP_ACCESSOR_OK` 进 gate。
- 已派第二步：mini bitmap 底层换 `SmallChunkArray<uint8_t,2048>`，单次分配 ≤2 KB。

## mini bitmap 块链（2026-12-14，master，gate 6/6）

- `0a9014be`（dev-3）：mini bitmap → `SmallChunkArray<uint8_t,2048>`（单次 ≤2 KB），字形读取经 `miniBitmapScratch[512]`；`bitmapAt` 加 length，块内零拷贝、跨块 ≤512 拷 scratch、超限返回 nullptr 回退 overflow；修复 `memset(&s.miniData)` 清掉 resolver 的真 bug（改为 memset 后重装 `bitmapAt`/`bitmapCtx`）。
- 真机 `mb1`：`Failed to allocate mini bitmap` 每页多次 → **2 次**；但 `abort=1`、渲染 7/24、中位 4644ms、`reclaim=2872`、`MinFree 348 / MaxAlloc_min 404`。
- 剩余失败点：`Failed to allocate mini intervals`、`buildAdvanceTable: failed to allocate staging`（疑似第二处 staging）、`request=80 maxAlloc=40 depth=1`。已派 dev-3 一并块链化。

## 全指标达标：24/24 页、abort=0、中位 ~1.1s（2026-12-14，master `c9d79cfc`，gate 6/6）

- `c9d79cfc`（dev-3）：确认 `SharedIntervals`（字体全局区间表）与 `miniIntervals`（每页子集）是两回事；后者是扁平数组且被 `EpdFontData.intervals` 消费，块链化需新 accessor，故先做**按 maxAlloc 的“保多少算多少”前缀预载**（`[PW] mini capped glyphs=`），避免整个 style 失败。

真机三轮（同书同脚本）：

| 轮次 | abort | 渲染 | 中位 | prewarm_fail | MinFree | MaxAlloc_min | reclaim |
|---|---:|---:|---:|---:|---:|---:|---:|
| `mi1` | 0 | **24/24** | **1076ms** | **0** | 6524 | 6900 | 0 |
| `mi2` | 0 | 14/24 | 3788ms | 5 | 192 | 628 | 147 |
| `mi3` | 0 | **24/24** | **1102ms** | **0** | 4892 | 5364 | 3 |

**截图验证**：`.pio/probe/mi3_ok.png` 显示完整清晰的中文正文（无花屏/缺字）。注意：**帧缓冲是 800×480 横屏布局**，按 480×800 解码会把内容剪切得像花屏——之前两次“花屏”误报都是解码方向错，不是渲染问题。

对照起点（T28+T30）：`abort 1/轮、渲染 8/24、中位 4131ms、MaxAlloc_min 2548→曾塌到 4 B`。

## 真机复现：封面流水线饿死堆导致开书失败（2026-12-15）

用户设备（default 固件、9 本最近阅读）日志 `.pio/probe/repro_live3.log`：

```
[HOME] File does not exist: /.crosspoint/epub_*/thumb_v2_226.bmp
[HOME] OOM: cover buffer (18240 bytes)
[EBP] Generating thumb BMP from JPG cover image
[ZIP] Failed to init inflate stream
[JPG] Not enough heap for JPEG decoder (13952 free, need 53248)
[EBP] Failed to generate thumb BMP from JPG cover image
[HOME] Failed to generate cover thumbnail: ...
（回主页后再次重试，无限循环）
[SCT] build fail site=buffer
[EHP] Couldn't allocate memory for buffer
[ERS] Failed during incremental section build   → 「索引失败：书籍无效」→ 退主页
```

全程 `Free 15,680 / MinFree 560 / MaxAlloc 2,036`。三个缺陷：JPG 解码需 53,248 B 仍尝试；`cover buffer` 18,240 B 反复失败且每次重试；进阅读器前未取消封面流水线。已派 dev-2 修（先算后试、失败持久标记、进阅读器取消流水线、保留解析缓冲降级）。

## 根因串起三个现象：主页封面吃 70 KB 不退（2026-12-15）

同一份真机日志的堆账：

```
[HEAP] home-enter   free=95,036
[HOME] thumb_v2_226.bmp 不存在 ×3（反复重生成）
[MEM] Free 23,684 / MinFree 10,820 / MaxAlloc 18,420   ← 掉 70 KB
[MEM] Free 11,148 / MinFree  3,096 / MaxAlloc  3,956
```

用户三个现象同源：
1. **开书失败**：`[SCT] build fail site=buffer` / `[EHP] Couldn't allocate memory for buffer`；
2. **内嵌图片黑边空白**：`ImageBlock::render` 解码失败时画黑框占位（`ImageBlock.cpp:353-355`），而 JPEG 解码要求 `MIN_FREE_HEAP = 20 KB + 32 KB = 53,248`（`JpegToBmpConverter.cpp:167-168`），当时仅 ~14 KB；
3. **翻页慢**：prewarm 因头寸失败 → 逐字 overflow（每页 200+ SD 读）。

已派 dev-2：进阅读器释放主页封面位图、封面失败持久化（不反复重试）、JPEG 解码前查 53,248 头寸。验收：`home-enter → 开书` 的 free 差距从 ~70 KB 降到 ≤10 KB。

## 真机崩溃报告与两次修复（2026-12-15）

加了仅测试环境编译的串口命令 `CMD:READ:<path>`（`src/main.cpp`，`ENABLE_SERIAL_INPUT_TEST` 下），从 SD 读出 `/crash_report.txt`：

```
Panic reason: abort() at PC 0x421ca417
[ERR] [PTX] Dropping line: TextBlock allocation failed
[OOM] request=64 maxAlloc=60 free=448 depth=0
[OOM] request=80 maxAlloc=60 free=448 depth=1
栈帧: GlobalNew.cpp:15 → ParsedText.cpp:686/703/1427
```

- `15b9aa22`（dev-2）：`addWord` 的 NFC 组合改栈缓冲，消除每词 `std::string`；真机复测后该崩点消失。
- 真机 `fix1` 又露下一处：`[OOM] request=80 maxAlloc=36 free=456 depth=1` → `GlobalNew.cpp:15 → HalFile::Impl unique_ptr → SdCardFont.cpp:2014`（overflow 字形读取时现开 `.cpfont` 文件，抛出版分配）。已派 dev-2 把 `overflowFile_` 改为字体加载时常驻 + 开文件前加头寸门禁。

## overflow 文件常驻 + 新崩点（2026-12-15，master，gate 6/6）

- `9552026a`（dev-2）：`.cpfont` 常驻句柄 + `HalFile` 分配改 nothrow；字形 overflow 不再每次现开文件。真机验证：`SdCardFont.cpp:2014` 崩点消失。
- 真机 `fix2`：`abort=0`（按脚本口径）、渲染 21/24、中位 2296ms；但**出现新的 panic**（脚本未计入，因为它只统计 `abort()` 文本）：
  ```
  [OOM] request=512 maxAlloc=452 free=1852 depth=2
  Guru Meditation: Store access fault
  栈帧: SdFat FatFile.cpp:846 ← HalStorage.cpp:207 ← Page.cpp:335 ← Section.cpp:905
  ```
  疑为分配失败返回 nullptr 未检查即当读缓冲使用。已派 dev-2 定位 512 B 请求来源并逐个检查返回值。
- 并派 dev-3 评估“布局期应急预留区”（`OomSafeNet` tier1 接线），以终结“每修一处又露一处”的循环。
- 工具：新增仅测试环境编译的 `CMD:READ:<path>`（`src/main.cpp`），用于从 SD 拉取 `/crash_report.txt`。

## 系统性根治：预留区重新武装（2026-12-15，master，gate 6/6）

`uye54hiz41h19vbm7lv9kx6c`（dev-3）找到真正的系统性问题：**tier1 预留区（`main.cpp:401 reserve(7KB)`）只在首次分配失败时释放一次，`reservationSpent` 永久为 true，之后再也不预留**——所以长段阅读从第二页起就没有安全网，abort 必然出现。

修复：新增 `OomSafeNet::rearmReservation()`（临界区深度 ≠0 时拒绝、成功后复位日志标志），在 `Section::loadPage` 末尾的页边界调用；预留区被使用时打一行 `[OOM] reserve used size/free/maxAlloc/site`（一页最多一行）。主机新增 rearm 与临界区拒绝断言。

**真机三轮（同书同脚本，24 页）**：

| 轮次 | abort | panic | 渲染 | 中位 | prewarm_fail | MinFree | MaxAlloc_min | reclaim | PTX |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `fix3` | 0 | 0 | **24/24** | **990ms** | 0 | 15,108 | 15,348 | 0 | 0 |
| `fix4` | 0 | 0 | **24/24** | **1003ms** | 0 | 15,108 | 13,300 | 0 | 0 |
| `fix5` | 0 | 0 | **24/24** | **995ms** | 0 | 9,316 | 5,620 | 0 | 0 |

截图 `.pio/probe/final_ok.png`（800×480 横屏解码）显示完整清晰中文正文，无花屏/缺字。

## Page::footnotes 未检查 resize（Store fault 真因）+ 复测（2026-12-15，master，gate 6/6）

- `e9c8e34c`（dev-2）：定位到 `[OOM] request=512 maxAlloc=452 depth=2` 那个请求是 **`Page::footnotes` 的 `SmallChunkArray` resize**，返回值未检查 → 空块指针被当读缓冲 → `Store access fault`（`FatFile.cpp:846 ← HalStorage.cpp:207 ← Page.cpp:335`）。已加检查与守卫。
- 真机复测：`fix7` `abort=0`、**24/24**、中位 **1019ms**、`prewarm_fail 0`、`MinFree 12,640 / MaxAlloc_min 12,788`、`reclaim 0`、`PTX 0`；`fix6` 为离群轮（18/24、中位 1919ms、MinFree 164）但**同样无崩溃**。
- 连同 `uye54hiz41h19vbm7lv9kx6c`（预留区 rearm）：`fix3/fix4/fix5/fix7` 四轮均 **24/24、~1.0s、零崩溃**。

## 章节页码总数冻结（2026-12-15，master，gate 6/6）

用户反馈：页脚章节总数边翻边变（`1/4` → `2/6`）。机制是 `Section::estimatedTotalPages()` 为字节比 EMA 估算，随增量构建不断修正。

- `6e112949`（dev-3）：新增 header-only `DisplayPageTotal`——`resolve()` 首次冻结估算值；构建完成后返回真值并清冻结；spine 变化或 `reset()` 重新冻结。`EpubReaderActivity` 持有实例，用于 `openReaderMenu` 与页脚两处显示，`onEnter` 重置。未改 `estimatedTotalPages`、KOReader 同步与 `getCurrentPosition`。
- 真机：`tot2` `abort=0`、24/24、中位 1012ms、`prewarm_fail 0`、`MinFree 164 / MaxAlloc_min 6900`；`tot1` 为离群轮（12/24、reclaim 4880）但同样无崩溃。

## 章节页码总数真正固定（2026-12-15，master，gate 6/6）

前一版（`6e112949`/`14c59d0c`）只改了菜单与 `displayTotalPages()`，但**页脚并不走那条路**：`renderStatusBar()` 里 `int pageCount = section->estimatedTotalPages()` 直接用了实时估算 —— 所以用户看到的数字仍在变。

- 本轮（lead 直接修）：`renderStatusBar()` 改用 `displayTotalPages()`；`displayPageTotal_` 改 `mutable`、`displayTotalPages()` 改 `const`（状态栏从 const 方法渲染）。
- 真机 `[TOT]` 日志证据（连续翻页，spine 253）：
  ```
  estimated=40 real=1  shown=40
  estimated=50 real=3  shown=40
  estimated=63 real=5  shown=40
  estimated=68 real=6  shown=40
  estimated=98 real=3  shown=40
  ```
  `estimated` 从 40 涨到 98、`real` 从 1 涨到 6，**`shown` 恒为 40**。

## 提交作者问题（2026-12-16）

Lead 此前用 `git -c user.name=lead -c user.email=lead@local` 显式覆盖了仓库配置，导致 **85 个提交（2026-12-13 ~ 12-16）作者为 `lead <lead@local>`**，全部已推送到 `origin/master`。仓库 config 本身是正确的用户身份 `aber0724 <69146982+aBER0724@users.noreply.github.com>`。

已停止显式覆盖；后续提交一律使用仓库配置的身份。已推送的 85 个是否重写作者（需 force-push）等待用户决定。

## 页码/百分比冻结真机验证（2026-12-16）

- `c1fce24c`（dev-3，cherry-pick 为 `8d1df786`）：删除"构建完成后换真值"，同一 spine 首次显示后恒定。
- `32fb7bdd`（dev-3）：新增 `[PCT]` 日志；把**用户可见**的百分比分母统一到冻结值（菜单 `openReaderMenu` 与 `GO_TO_PERCENT` 初始值），内部实时值不动。
- 真机 `[TOT]` 验证（`.pio/probe/freeze_verify.log`）：
  ```
  spine=256 building=1 estimated=15 real=2 shown=15
  spine=256 building=1 estimated=7  real=1 shown=15
  spine=256 building=1 estimated=6  real=1 shown=15   ← 恒定
  spine=254/255/257 … shown 各自重置（切章正确）
  ```
- `[PCT]` 观察窗口内 `pct=94` 恒定。
- 代价：冻结值可能不准（上例 shown=15 而 real=1~2），已向用户确认偏好。
- 工具：截图解码方向逐屏不一致（面板 framebuffer 与 UI 旋转组合），结论一律以串口日志为准。

## Reviewer 修复批次 1（2026-12-16，gate 6/6）

- `b21e3d43`（dev-4，cherry-pick `fedc9158`）：必须修 2（`Section::loadPage` 临界区只包加载、rearm 移到临界区外并在页边界重试、失败不算已恢复）+ 必须修 6（`freeStyleMiniData` 真实 reset `miniBitmapChunks` 并失效 `miniBitmapReady`，metadata-only 不再发布旧位图）。新增 `run_oom_rearm_boundary_test.py`、`run_sd_font_mini_bitmap_release_test.py`。
- `93eda9d8`（dev-3，cherry-pick `e96d46f5`）：必须修 3（`Page` 析构先取 `residentBytes` 再析构元素，消除 UB；`pageBytesRegistered_` 使 add/remove 对称；`addPage()` 移到构造函数）+ 必须修 7（新增 `liveTotalPages()`，`launchKOReaderSync` 的 totalPages 改用它，冻结值只用于 footer/菜单/截图）。
- 真机复测：`rev2` `abort=0`、**24/24**、中位 **1107ms**、`prewarm_fail 0`、`MinFree 10,604 / MaxAlloc_min 10,740`、`reclaim 0`、`PTX 0`；`rev1` 为离群轮（21/24、4762ms、MinFree 680）但同样无崩溃。

## 首页多高亮修复 + 真机复测（2026-12-16，gate 6/6）

- `fe574bff`（dev-2，cherry-pick `452ee497`）：首页菜单局部刷新改为**清除"上次渲染实际高亮的那一行"（记录值，不再用 `selector - recentBooks.size()` 重新推导）**；检测到索引漂移时**强制全刷**。新增 `run_home_menu_update_test.py`。
  根因与我的判断一致：封面列表异步变化导致 `selector - recentBooks.size()` 映射位移，旧高亮行落在脏区之外 → 两行同时高亮。
- 真机 `hm1`：`abort=0`、**24/24**、中位 **1107ms**、`prewarm_fail 0`、`MinFree 13,940 / MaxAlloc_min 15,348`、`reclaim 0`、`PTX 0`。
- 插图真机验证不可行：当前设备 SD 只有 `/Books/余华作品全集(套装共13册)...epub`（纯文字），漫画及其它书均不存在（用户换过设备/卡）。已改为让 dev-2 用**主机合成 fixture** 验证解码路径（小图须成功、大图须干净占位）。

## 图像解码主机夹具（2026-12-16，gate 6/6）

- `f96b0d24`（dev-2）：用**真实转换器 + 真实 JPEGDEC** 的主机夹具验证——135×226 与 600×800 在 **24 KB** 预算下均能解码；低于门槛时按新门禁拒绝（不再固定 53 KB）。新增 `test/run_jpeg_decode_fixture_test.py`。
- 真机插图验证仍不可行（当前 SD 只有纯文字书）；结论以主机夹具 + 用户自有设备验证为准。

## extractLine 失败传播（2026-12-16，gate 6/6）

- `c6c5a30c`（dev-3）：`extractLine` 由 void 改 bool（13 个失败出口 `return false`、两条成功路径 `return true`）；`layoutAndExtractLines` 失败时置 `lineDropped_` 并跳过 `eraseFront`（保留 token）；新增 `lineDropped()/clearLineDropped()`；`ChapterHtmlSlimParser` 两处调用点检查后置 `pageBuildFailed_`，经 `parseStep → PageLineOom → Section` 上报。至此 reviewer 必须修 5 的**两半都已完成**。
- 真机 `el1`：`abort=0`、渲染 22/24、中位 1112ms、`MinFree 1164 / MaxAlloc_min 1140`。

## Reviewer 修复批次 2（2026-12-16，master `635efe3f`，gate 6/6）

- `ee915475`（dev-3，cherry-pick `2f0c74fa`）：必须修 1（EOF：`finishParse` 检测 `pageBuildFailed_`/`lineDropped` 并拒绝提交最后页；`Section::finalizeBuild` 检查 `finishParse()` 返回值，否则 `failBuild(PageWrite)` + abandon）+ 必须修 2 的深度部分（图像 start handler 5 个早退点改为置 `pageBuildFailed_`，XML 深度不再错位）。
- `0856a20e`（dev-3，cherry-pick `de4ac2af`）：必须修 3（`liveTotalPages` 直接返回 `estimatedTotalPages()`，inactive partial 不再用 watermark）+ 必须修 4（`displayTotalPages` exact 条件改为 `!building && !isPartial`；`GO_TO_PERCENT` 初始值改用 `liveTotalPages`）。
- `c44a9f44`（dev-4，cherry-pick `635efe3f`）：建议修 5（`Section::loadPage` 用 `validAttempt`——有效尝试失败也 rearm、越界不 rearm；`renderContents` 释放页后新增 rearm 重试）+ 建议修 7（`SharedIntervals::adopt` 移除默认 deleter，改为必需参数）+ 测试（rearm 两真实源 + 两个 mutation）。
- 真机 `fp1`：`abort=0`、渲染 23/24、中位 **1098ms**、`prewarm_fail 2`、`MinFree 4304 / MaxAlloc_min 3188`、无 panic。
- 仍待办（已派）：裸 `new Page`（`ChapterHtmlSlimParser.cpp:210,742,752,1582,1589`）与 `ImageBlock.cpp:544` 的 throwing `resize`（dev-2）；测试缺口 B2/B3（dev-4）。

## Reviewer 修复批次 3（2026-12-16，master `809ba7e2`，gate 6/6）

- `14fb4be4`（dev-4，cherry-pick `a79f5ae9`）：B2——断词宽度块定点拒绝（nothrow new 钩子 + breakOffsets 存根拒绝下一个 512 B 宽度块），新增 256→257 边界用例（命中宽度块、无半写、原词与 256 词数不变）+ 健康堆对照。
- `e10e58cc`（dev-2，cherry-pick 后为 `809ba7e2` 的父）：图像失败路径保持 XML 深度并置失败；新增 `newPage()`（nothrow）替换全部**裸 `new Page`**（`grep "new Page()"` 归零）；内联图像路径改为**不抛的存储**（`ImageBlock.cpp` 的 throwing `resize` 移除）。新增 `run_image_failure_depth_test.py`。
  - 合并冲突解决：`ChapterHtmlSlimParser.cpp` 5 处冲突**取 dev-2 版本**（它覆盖了 dev-3 早先的深度修复并额外解决裸 `new Page`）；解决后 `pageBuildFailed_` 引用 11 处、`newPage(` 9 处、裸 `new Page()` 0 处。
- B3（PageImageArenaTest 的 inventory/UBSan 负对照）已单开给 dev-4。

## 重复提交拦截 + 真机复测（2026-12-16，master `bbe2fec9`）

- dev-2 又交了 `0c997a1c`（`nothrow page allocation and a heap-checked path read`），经比对与已合入的 `e10e58cc` 是**同一批改动的另一版实现**（`git diff e10e58cc 0c997a1c` 达 39 文件）。已核实 master 现状：`ImageBlock` 用固定 `char imagePath[kMaxPathLen]` + `readBoundedPath`（throwing `resize` 已消失）、`new Page()` 归零、`newPage()` 9 处。
- 已要求 dev-2 **rebase 到最新 master，只交 master 真正缺的部分**（例如 `run_image_path_bounded_read_test.py` master 没有）；若已被覆盖则直接回报“无增量”，不为交东西而改代码。
- 真机 `img1`：`abort=0`、无 panic、渲染 20/24、中位 **1125ms**、`MinFree 1228 / MaxAlloc_min 2036`。

## B3 测试补全 + 无增量确认（2026-12-16，master，gate 6/6）

- `629e182e`（dev-4）：B3——`PageImageArenaTest` 补两页共存 inventory 计数、失败/成功两条路径的析构计数（不双扣）、UBSan vptr 负对照。
- dev-2 回报：master 已覆盖 `newPage` + 固定缓冲 `readBoundedPath` 及其测试，**无增量、未提交**（符合我“不为交东西而改代码”的要求）。
- 已派 reviewer 做**第三轮复审**：重点是我手工解决的那 5 处冲突是否丢失 dev-3 语义、两套失败上报路径（`pageBuildFailed_`/`lineDropped_`）是否自洽、`liveTotalPages` 与冻结显示的交互、rearm 恢复点覆盖。

## T58 宽度/断行失败 + T50 图像路径链（2026-12-16，master `eb6c1e46`，gate 6/6）

- T58（dev-3，`563eb512`+`94e6efe2`+`5ba23196`）：`calculateWordWidths` 宽度块被拒、`computeLineBreaks` 的 dp/ans 被拒、`computeHyphenatedLineBreaks` break 表被拒三处均置 `lineDropped_ = true`；`layoutAndExtractLines` 两处检查并提前 return；经 `pageBuildFailed_`→`parseStep PageLineOom`→`Section failBuild` 不写缓存。反证用**堆饿死**（非 test 后门）。
  - **注意**：dev-3 首报的提交号 `94e6efe2` 只含测试，生产修复实际在 `563eb512`；已核实后补合。
- T50（dev-2，`cfb88b38`）：图像路径构造改为**零堆分配**，探测失败置 `pageBuildFailed_`；新增 `test/run_image_path_chain_test.py`。

## 侧边上下键修复（2026-12-16，dev-4 `eaf3edfd`）

- 新建 `src/input/SideButtonMap.h`：`kPhysicalUpper = HalGPIO::BTN_DOWN(5)`、`kPhysicalLower = HalGPIO::BTN_UP(4)`（`8e3747d2` 记载的 X4 反向极性怪癖）；`static_assert` 锁死；`resolve(layout, followOrientation, orientation)` 一张表给出 `up/down/previous/next`。
- `MappedInputManager::mapButton` 改走该表：`Button::Up/Down` 用 `side.up/down`（菜单遵守 sideButtonLayout，Disabled 回退 PrevNext 保证可导航）；`PageBack/PageForward` 用 `side.previous/next`（语义翻页不镜像，Landscape CCW 保留 swap；Disabled 置 kNone）。
- 串口注入新增 `PAGEBACK`/`PAGEFORWARD`（`src/main.cpp`），`run_side_button_polarity_test.py` 进 gate。
- 真机验证：`NAVNEXT/NAVPREVIOUS` 高亮行 146→186→226→186（菜单方向正确）；`PAGEFORWARD`/`PAGEBACK` 每按一次 3 条 `[ERS]`、无 abort、无 PTX guard。
- 仍待用户物理按键确认极性（文档证据，未经实测）。

## 第四轮复审（reviewer `bpb506l1t8k9ww3j0vwktdzc`，对 master `6a2179dc`）

- **阻断**：`ParsedText.cpp:875-878`（关闭断词时 `computeLineBreaks` 最终断行索引表 `push_back` 拒绝）只 `++tokenCapacityDrops_` 不置 `lineDropped_`；真实探针 `rejectBlock=8 refused=1 emittedWords=64 tokensLeft=192 lineDropped=0`。已派 dev-3。
- **建议修**：`SideButtonMap.h:47-68` NextPrev+Inverted+follow 两次轴反转相消（顺序错：应先 layout 交换再镜像）；`ButtonRemapActivity.cpp:43-61,111-124` 提示指向反动作；`run_image_path_chain_test.py` / `run_side_button_polarity_test.py` 负对照只变异副本文本、未真跑变异源。已分派 dev-4 / dev-2。
- **已确认无问题**：宽度表/DP-ans/断词 break 表三处 `lineDropped_` 与两处 layout 检查；T50 图像路径链（view/固定栈缓冲、无 std::string 拼接、失败置 `pageBuildFailed_` 且 XML 深度不变）；Disabled 只禁分页；物理极性 + `static_assert`；NavNext/Previous 无额外双重交换。

## 测试负对照改为真变异（2026-12-16，dev-2 `bc3cdf14` → master `39b89f2b`）

- `test/run_image_path_chain_test.py`：负对照改为**真改写生产源文件并重跑**，实测检出：`probe failure no longer fails the build`（1 契约）、`src/alt are std::string again`（4 契约）、`path-too-long no longer fails the build`（1 契约）；helper 变异触发 SIGABRT。gate 6/6。
- 回应第四轮复审「新负对照仅变异副本文本、未真跑变异源」。

## 断行表定点注入（2026-12-16，dev-3 `3fb83e54`）

- 按块序号（标定值 **34**，非 reviewer 猜的 8）定点拒绝最终断行表；gate 6/6。
- Lead 独立真变异验证：去掉 `ParsedText.cpp:881`（非断词路径）的 `lineDropped_ = true` → 测试 `rc=1` FAIL ✅。
- **发现新缺口**：去掉 `ParsedText.cpp:963`（断词路径）的 `lineDropped_ = true` → 测试 `rc=0` 仍通过 ❌。已派 dev-3 补该档并自检全部 `lineDropped_` 站点的测试覆盖。
- dev-4 `7b350dd4` 因基于旧基线 cherry-pick 冲突，未合；已改派 **S2** 策略（菜单上下与 `sideButtonLayout` 解耦），待其新提交。

## 侧键 S2（菜单空间轴与 layout 解耦，2026-12-16，dev-4 `bb55e7c1`/`7b350dd4`/`2979cb9c`）

- `SideButtonMap::resolve` 改为：菜单 `up/down = spatialUp/spatialDown(followOrientation, orientation)`（**与 layout 无关**）；翻页 `previous/next` 走 `sideButtonLayout`，Landscape CCW + follow 时 swap，`Disabled` 置 `kNone`（菜单不受影响）。
- 附带：`bb55e7c1` 键盘侧键提示按 resolved roles 排序；`7b350dd4` remap 页改用物理键身份（`wasPressedPhysicalSideUpper/Lower`）。
- 测试改为 S2 不变式 + 三个真变异负对照。
- **Lead 独立变异验证**：①删掉 `spatialUp` 的 Inverted 镜像 → 测试 `rc=1` FAIL；②把 layout 重新接回菜单轴 → `rc=1` FAIL。两者均被检出。

## 断词路径定点注入 + 全站点变异自检（2026-12-16，dev-3 `37167fcd` → master `26ef8ab6`）

- 新增断词路径断行表注入（rejectBlock=6）与 dp/ans 注入（rejectBlock=16）。
- **Lead 独立复核其自检表，结果逐条一致**：`713 rc=0 NOT COVERED`；`745/785/881/963 rc=1 COVERED`。此前我发现的 963 缺口已补上。
- `713`（`extractLine` 返回 false 后置位）未覆盖，原因是夹具 `TextBlock` 为空实现。已授权在**仅测试夹具侧**使其可失败（禁止在 `lib/Epub/` 加任何测试钩子），并要求反证。

## 713 覆盖完成（2026-12-16，dev-3 `965bc102`）

- 仅测试夹具新增 `g_refuseTextBlockAllocation`（夹具 `operator new` 在 `size == sizeof(TextBlock)` 时拒绝），使**真实** `extractLine` 自然返回 false；生产代码零改动（已核实 `git show --name-only` 无 `lib/` 文件）。
- **Lead 独立复核全部 5 个站点，5/5 COVERED**：去掉 713/745/785/881/963 任一处 `lineDropped_ = true` 均 `rc=1` FAIL。

## 第五轮复审（reviewer `iz2wuerpwjqb7hhd4p4ekpus`，对 master `31fc6362`）：**不建议发布**

- **已确认无问题**：T58 五个 `lineDropped_` 站点逐点独立编译删除，5/5 rc=1；并确认触发对应**真实分配失败分支**（713 = 真实 `new (nothrow) TextBlock` 96B 拒绝；745 宽度表；785 DP/ans resize 块 16；881/963 = `LineBreaks::push_back` 34/6）。S2 菜单/分页 24/24 矩阵通过。
- **阻断（续报，Lead 上轮分派过窄未修）**：
  1. `ImageDecoderFactory.cpp:29-37,45` 解码器初始化用**普通 `new`**；`ChapterHtmlSlimParser.cpp:377-410,577` 长 style/class/id 仍 throwing。两份 cpp 在 `6a2179dc..31fc6362` **未改**。
  2. `kImagePathCap = 512`（`:29`）拒绝 550B 合法 URI（实测 ZIP 可读）；≥503B alt 静默丢弃；坏图/低堆探测失败被合并为整节失败，alt 回退无效。
- **阻断（新）**：`run_image_path_chain_test.py:119-125` / `run_image_path_build_test.py:83-94` **原地改写真实生产源**再用 `finally` 恢复；SIGKILL 实测 rc=-9 且残留变体（`pageBuildFailed_` 被删）。
- **建议修**：倒置键盘侧键提示仍反（`KeyboardEntryActivity.cpp:943-947` + 主题 + `GfxRenderer.cpp:438-458`）；`wasPressedPhysicalSideUpper/Lower` 实际经空间镜像、名不副实；X3 直立左键 `BTN_UP=4` 约定未迁移（左键变增加）；`docs/fork-features.md:78` 仍写 layout 控制菜单；多处测试仍为片段检查。
- 已分派：dev-2（三条阻断 + 测试不再触碰生产源）、dev-4（输入侧四项 + 文档）、dev-3（日志标签）。

## 第五轮三条图像阻断修复（2026-12-16，dev-2 `84b21675`）

- ① 解码器初始化改 `makeUniqueNoThrow` + 判空 + 日志（`ImageDecoderFactory.cpp`），不再用普通 `new` 终止进程。
- ② `kImagePathCap` 512 → **1024**，URI 缓冲扩为 `pathA/pathB`，`src` href 存 arena；alt 改为**软失败**（图坏/探测失败回退 alt，不再整节失败）。
- ③ `run_image_path_chain_test.py` / `run_image_path_build_test.py` 改为临时副本/shadow include，**不再改写真实生产源**（已核实无 `write_text` 目标为生产文件）。
- Lead 核实四点全部成立；`run_gate.py` 6/6。

## mapButton 真跑 harness（方案 B，2026-12-16，dev-4 `c2304d93`）

- 新增 `src/input/ButtonMap.h`（83 行）作为**唯一决策点**，返回硬件位掩码；`NavNext/NavPrevious` 组合逻辑也在内；`mapButton` 只剩建 Context + 遍历掩码。
- golden 表 `test/button_map/ButtonMapGolden.h`（264 行）由 `gen_golden.py` 按 **531a6566 的真实旧代码**转写生成；runner 先校新鲜度再逐行断言。
- Lead 独立复核：抽查 4 个关键行（Inverted 的 Up/PageBack、NavNext 的 Inverted/CCW）与旧代码手算一致；三个独立变异（NavNext 提前 return、删前键镜像、把 layout 接回菜单轴）**全部 rc=1 FAIL**。
- Portrait 上槽 `>`→`<` 的原因已写入 commit message 与 `docs/fork-features.md`。
- `run_gate.py` 6/6（86 suites）。

## 第六轮复审（reviewer `m81f4kgmhpqcptibn8f7tshi`，对 master `cabf9d02`）：**不进发布检查点**

- **已确认无问题（重要）**：reviewer 独立编译 `31ae2093` 的真实旧 switch，逐行重算 golden **264/264**；旧新 wrapper 对比 **811,008/811,008** 全同（24 前键排列 x 24 设置 x 11 逻辑键 x 128 GPIO 态）。remap 机身键、X3 左/右语义恢复、factory nothrow、class/style/dir view、两个图像 runner 的 SIGKILL 隔离均通过。
- **阻断 1（输入）**：键盘箭头**四种组合全反**。reviewer 从**实际内置 NotoSans 8 位图**复算：主题按 `(glyphY, -glyphX)` 旋转作图，用户所见坐标里 `<` 指向下、`>` 指向上。槽位顺序修复正确应保留，**动作字形要反过来**；并判定“直立 `>` 变 `<` 是回归”，dev-4 的原论证不成立。
- **阻断 2-5（图像）**：长 `id` 仍 throwing（`pendingAnchorId` owning string + `new ParsedText` + 懒提取两处 `char*` 隐式构造）；**真实 OOM 与坏图未分开**（OOM 走 alt/skip 后仍正常提交缓存，正常图片可长期缺失）；1024 边界越界（`appendPath` 允许正好 1024、`normalisePathTo` 失败不更新长度仍写终止符）；`ImageBlock.cpp:575-594` 的 `srcLen + 1` 回绕。
- **建议修**：golden 新鲜度检查**读的是已被改写的文件**（改一行仍 rc=0）；`uint8_t` 设置直接初始化 `bool` 触发 `-Wnarrowing`；alt 上限 1015 B；`docs/fork-features.md:79` 措辞条件不符。
- 已分派：dev-4（键盘字形 + golden 新鲜度 + narrowing + 文档）、dev-2（四条图像阻断 + alt 边界）。

## 第六轮输入侧修复（2026-12-16，dev-4 `f99af611`）

- 键盘箭头按 reviewer 的**位图证据**反转：上槽键做什么动作就画对应箭头（`>` 指向↑、`<` 指向↓），槽位顺序保留；相对原代码只有 `Inverted + follow 关` 一例真正变化。
- golden 新鲜度改为**生成到临时路径再逐字节比** + 损坏行负对照；golden 加 `.clang-format DisableFormat` 保持稳定。**Lead 独立验证：改 golden 一行 → rc=1**（此前该检查永不失败）。
- `uint8_t` 设置显式转 `bool`；`docs/fork-features.md` 补 “with following enabled” 条件。
- `run_gate.py` 6/6（86 suites）。

## 第六轮四条图像阻断修复（2026-12-16，dev-2 `c406d79c`）

- ① 长 `id`：`pendingAnchorId` 由 owning `std::string` 改为 `char[kMaxAnchorIdLen]` + `uint16_t len` + `std::string_view` 视图。
- ② **OOM 与坏图分开**：`ImageDecoderFactory::getDecoder(path, bool* outOfMemory)`；解析器聚合 `probeOom = probeOom || extractOom || decoderOom || dimsOom`，真实 OOM 走 `ParseErrorReason::ImageOom` + `pageBuildFailed_`（整节重试），不再当正常构建提交缓存。
- ③ 路径终止符改为**仅当 `resolvedOk` 时写** `pathA[pathALen]`。
- ④ `srcLen` 边界改为直接比较 `srcLen >= kBlockBytes`，不再用 `srcLen + 1`（`UINT32_MAX` 回绕）。
- alt 改流式；`run_image_path_chain_test.py` 新增 8 个变异，**正好覆盖这四条**（Lead 实跑确认：probe OOM / 终止符未校验 / 长度回绕 / alt 丢弃 均被检出）。
- Lead 逐条核实 + `run_gate.py` 6/6。
