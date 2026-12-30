# 2026-12 固定层数优化轮报告（基线 3b4aeea）

- **目标与约束**：不修改思考层数与时间策略（引擎 `depth` 默认与 `dynamicDepth` 默认不变，不做软预算/占满限时）。
  先实施并验证纯提速/简化（搜索行为逐位不变），再对搜索行为改动采用「先合并初筛 → 开关 isolate → 组合确认 → 样本外种子复现」流程。
- **基线**：2026-12-29 开轮时将 `benchmark/head_engine/` 从 `78396b4`（sprint3，无 `qStrict`/`ttShallow` 字段）
  刷新到当时 git HEAD `3b4aeea`（sprint4 定稿），并在本轮全程固定为 `head_engine` 快照（namespace `nchead`）。
- **赛制**（代码级 `VsHeadCode.exe`）：规则 0..3 分别测，每规则先后手各 20 局（奇偶交替执先，40 局/规则），
  `d10`、`dynamicDepth=false`（严格 10 层）、8 线程、`timeLimitMs=5000`、80 步判和，双方引擎默认随机策略
  （`randomness=1, randomGap=16, randomPlies=10`），每局独立种子、逐局新建实例并清 TT。
  **下文比分口径统一为 `候选NEW : HEAD : 和`，括号内为决胜差 `NEW−HEAD`（或 `决胜差/决胜局数`）。**
- **本机**：16 逻辑核，VS2022 v143（MSVC 14.44.35207），Release `/O2 /GL /Oi` + `link /LTCG`（双方同编译参数）。

## 1. 最终结论（TL;DR）

1. **纯提速与简化批 A 全部保留**（提交 `098d7c5`）：
   - 单线程 `OrderProbe` 48 局面（4 规则 × 开局/中局）节点数、估值、PV 与基线**逐位一致**；哈希/对称公式经全量与随机对拍**逐位一致**。
   - 在 HEAD 与 WORK 同开 LTCG 的前提下，纯代码改动带来单线程 **NPS +20.8%~+40.0%**（总节点 8,441,918 逐位相同，总耗时 5880ms→4645ms，**总体 NPS +26.6%**）；
     多线程烟雾中 8 线程 NPS 较 HEAD 引擎提升 **+16%~+37%**。
   - 构建层另启用了 LTCG（MSBuild Release 与 benchmark 脚本，双方同时受益）。
2. **搜索行为改动定稿只开启 `pvsFix`**（默认 `true`），`ttFlagFix` 与 `smpPromptStop` 默认 `false`（保留开关与白盒测试）：
   - `pvsFix` 修正了原 PVS 要求 `alpha/beta` 双侧有限导致开放窗口下形同关闭的问题，并加入根节点非首走法零宽试探。
   - 6 个种子（1..6，共 **960 局**、622 个决胜局）对固定基线 `3b4aeea` 合计
     **`332:290:338`（决胜净 +42/622，约 +1.68σ）**：
     规则0 **+38/152**（6 种子中 5 个为正）、规则1 +4/218、规则2 +9/143、规则3 −9/109（噪声带内）。
     三个独立的 2 种子块全部为正（**+13/209、+18/206、+11/207**），5/6 个单种子为正。
     收益集中在执先转化（候选执先决胜 **198:121**，净 +77；执后 134:169，净 −35）。
   - 8 线程对战内 NEW 平均 **NPS +26.6%**（15.13M vs 11.95M），总搜索耗时 −8.3%；超时 H=0 / N=12（占全部走子约 0.04%）。
   - 注意：`pvsFix` 并非降节点改动（单线程 `OrderProbe` 节点开局 +12.2%、中局 +4.6%），但等深实战强度为正、单位时间吞吐更高——
     再次印证本仓库「节点初筛只作参考，强度结论必须来自直接对抗」的规范。

## 2. Phase 0：基线与测量环境修正（提交 fb15092）

发现并修正了两个会让 A/B 失真的工程问题：

1. **基线落后且 CLI 默认值暗降候选**：原 `head_engine/` 停在 `78396b4`，而 `vs_head_engine.cpp` 与 `orderprobe.cpp`
   的 `qStrict`/`ttShallow` 位置参数默认值为 `0`，不传满位置参数就会把候选侧强制设为 `false`。
   已刷新 `head_engine` 到 `3b4aeea`，并将两者 CLI 默认值对齐为 `true`（`OrderProbe` 在 `qstrict/ttshallow` 上也改为对 HEAD/WORK 同步赋值）。
2. **构建缓存与 LTCG**：
   - `build_tools.bat` 原缓存门只看 `obj/new/ninechess.obj`，只改 `ninechess_ai_ab.cpp` 或改 `CFLAGS` 会链接旧 obj；现每次强制重编 `obj/new` 与 `obj/head`。
   - `build_tools.bat` 原调用 `vcvars64.bat`，其内部 `reg.exe` 在沙箱安全策略下被拦截导致 SDK `INCLUDE` 缺失（`crtdbg.h` 找不到）。
     现改为纯文件系统 `dir` 探测 MSVC/SDK 目录直接设置 `PATH`/`INCLUDE`/`LIB`（不调用也不绕过 `reg.exe`），并启用 `/GL` 与 `/LTCG`。
   - 三个 MSBuild 工程（`NineChessConsole`、`RuleHarness`、`NineChess` GUI）Release 配置补齐 `LinkTimeCodeGeneration=UseLinkTimeCodeGeneration`
     （GUI 另补 `WholeProgramOptimization`）；工程文件保持 UTF-8 **带 BOM** + CRLF。
3. **基线等价与回归**：刷新后 `OrderProbe`（WORK 与 `OrderProbeHead`）在 48 个局面上节点/估值/PV 逐位一致；
   `Run-All-RegressionTests.ps1`（4 规则白盒 + 6 项 Console 黑盒）、Release `RuleHarness`、`EvalProbe`、`SearchRegression`、`selfcheck` 全部 PASS。
   小试点测速：32 局 `VsHeadCode` 耗时 97s（约 3s/局），据此采用按单规则拆分的短进程调用落盘日志。

## 3. Phase 1：纯提速与简化批 A（提交 098d7c5，逐位等价）

改动清单（全部保持搜索语义、TT key 值与走法顺序不变）：

- **模型终局快路径去堆分配**（`ninechess.h/.cpp`）：新增 `setGameOverState(Players)` 只写 `m_winner`、`m_selectedPos`、`status`
  与 `pendingCaptures`；`updateView` 下传至 `tryFinishAfterPlaceOrMove/tryFinishAfterCapture/trySetWinnerFromMaterialOrBoard/tryHandleBlockedTurn`
  （默认参数 `true` 不影响外部调用）。`placeFast/captureFast` 在终局不再构造中文 `std::string`（原字面量 22~42 字节超 MSVC SSO，每终局叶子一次堆 new/delete）。
  安全接口与 Console 提示文本逐字不变（黑盒测试验证）。
- **普通/编号哈希加速但哈希值逐位不变**（`ninechess_common.h`）：
  - `getHashLite()` 的两路 24-bit 位展开改为 3 次 8-bit 查表；拆出自由函数 `hashLiteBoards(...)` 供对称视角直接调用。
  - `hardHashLayerTerm` 用预计算 `LayerTermTable`（按 `(layerIndex, p1Pos, p2Pos)` 查表，消除每次 2 次 `hashMix64` 乘法）；
    `hardHashCombine` 的 `historySize` 种子用预计算表。全量 16.7M 种 24-bit 位展开 + 30 万组随机输入与旧公式逐位对拍一致。
- **对称规范化 key 逐位不变地提速**（`ninechess_symmetry.h/.cpp`）：
  - `build` 按 `m_lineCount`（几何）缓存，几何不变时 `setChess` 直接复用，不再每次重建 `posMap/lineMap/targetSource`。
  - `mapBoard` 改 `SymmetryVariant::boardLut[3][256]` 三次查表 OR；`viewHash` 直接用 `hashLiteBoards`（去掉临时 `ChessData` 构造）；
    历史项用进程级**堆上**一次性单例表 `historyTable()`（16×16384，按 `key & MILL_KEY_USED_MASK` 查表，消除每视角 `mapMillKey` + `hashMix64`）。
  - 2 万随机/合成高历史局面 × 16 视角的 `viewHash` 与 `canonicalHash` 对拍逐位一致（覆盖到最多 80 条 `millHistory`）。
- **AI 热路径简化与去原子**（`ninechess_ai_ab.h/.cpp`）：
  - `MoveList::MAX_COUNT` 256→64（`canFly` 要求 ≤3 子故飞子最多 3×21=63，非飞 ≤12×4=48，开局 ≤24，提子 ≤12 → 最多 63 步），栈帧占用减至约 1/4。
  - `SearchContext::stats` 改用普通 `uint64_t` 的 `LocalStats`（每线程独占，`join` 后汇总），消除每节点数次 `lock xadd`；公共 `SearchStats` 不变。
  - `evaluate` 复用 `onBoard1/2`、`inHand1/2`；直线规则（0/2/3，每点恒 2 线）`pointValueDiff` 直接用 `2*onBoardDiff`，
    `countPointValue` 改 256 项字节表；`EvalProbe` 独立公式验证逐位一致。
  - `search` 复用重复检测已算出的 `makePlainHash` 作为 plain 分支 TT key（同值少算一次）；`quiescence` 增加与 `search` 同频的节流中断检查。
  - `applyExactRootScoring` 抽取共用 `scoreGroup` lambda 消除串/并重复；并行分支按 worker 复用一个 `SearchContext`
    （每任务重置 `killers`/`history`/中断与计数器/累加器/`realTrail` 以保证与全新实例等价、根分与调度顺序无关），
    统计经 `workerStats[workerId]` 在 `join` 后单线程汇总（无数据竞争）。

**逐位等价验收**：48 局面 `OrderProbe`（节点、估值、PV）与 Phase 0 基准 100% 一致；`EvalProbe`（4 配置×120 局）、
`SearchRegression`、`selfcheck`、白盒与黑盒回归全部 PASS。

**纯代码提速幅度**（双方都已开 LTCG 的 `OrderProbe` 单线程对照，同 48 局面）：

| 探测块（rule, warmPlies） | 节点数（W==H） | 耗时 HEAD→WORK | NPS 提升 |
|---|---|---|---|
| (0, 6) | 1,068,010 | 729ms → 562ms | +29.7% |
| (0, 24) | 508,948 | 246ms → 189ms | +30.2% |
| (1, 6) | 1,484,547 | 966ms → 717ms | +34.7% |
| (1, 24) | 25,309 | 28ms → 20ms | +40.0% |
| (2, 6) | 2,397,099 | 2193ms → 1816ms | +20.8% |
| (2, 24) | 1,278,199 | 724ms → 546ms | +32.6% |
| (3, 6) | 1,071,622 | 682ms → 540ms | +26.3% |
| (3, 24) | 608,184 | 312ms → 255ms | +22.4% |
| **合计** | **8,441,918** | **5880ms → 4645ms（−21.0%）** | **各块 +20.8%~+40%，总体 NPS +26.6%（耗时 −21.0%）** |

多线程 32 局小烟雾（0 超时、0 非法指令）：同进程 NEW 相对 HEAD 引擎 NPS 规则0 +37%、规则1 +33%、规则2 +16%、规则3 +32%。

## 4. Phase 2：搜索行为改动的合并初筛、isolate 与定稿

### 4.1 三个候选开关与白盒

- **`ttFlagFix`**：原 `search` 在 `probeTransposition` 收紧局部 `alpha/beta` 后，入库仍用**探表前** `originalAlpha/originalBeta` 判定
  `EXACT/UPPER/LOWER`，会把收紧窗口内的 fail-low/high 界值误标为 `TT_EXACT` 并在后续探查中直接当真值返回。开关开启后改用探表后窗口 `searchAlpha/searchBeta`。
  白盒 E 节（`searchregression.cpp`）在「先窄后宽自然收紧 TT」采样下：`ttFlagFix=false` 247 例收紧样本出现 **22 例误标**（约 8.9%），
  `ttFlagFix=true` 284 例收紧样本 **0 违规**。
- **`pvsFix`**：开启时非根 PVS 条件从 `alpha > -INF && beta < INF` 改为 `alpha + 1 < beta`（开放窗口不再废掉 PVS），
  并在 `searchRoot` 对 `i>0` 先做零宽试探（maximizer `[alpha, alpha+1]`、minimizer `[beta-1, beta]`），仅当 `value > alpha && value < beta` 全窗重搜。
  **不改 LMR 重搜条件 `value > alpha`**（2026-10 实证红线）。白盒 F 节验证 `pvSearch=false` 时 `pvsFix` 开关结果逐位等价、开启时同配置可复现。
- **`smpPromptStop`**：worker 在 `search/quiescence` 节流与根循环检查 `m_masterDone`，主线程完成目标深度后立即退出不被采用的在飞迭代。
  **初版实现暴露重大交互 bug**：`m_masterDone` 在主线程结束后残留 `true` 未复位，导致随后的 `applyExactRootScoring`
  组代表搜索也被当作尾活中止（诊断实测根分表只剩 1 组候选、大幅筛偏）。已在 Lazy SMP `join()` 后与 `applyExactRootScoring` 入口均复位
  `m_masterDone=false`，并加白盒防回归（预置脏 `m_masterDone=true` 后根分表与选招逐位一致）。

### 4.2 全部对抗臂汇总（统一 `候选:HEAD:和`）

| 臂（驱动参数 21/22/23 = ttFlagFix/pvsFix/smpPromptStop） | 规则0 | 规则1 | 规则2 | 规则3 | 合计（决胜差） | 超时 H/N | NPS 对比 |
|---|---|---|---|---|---|---|---|
| 三合一初筛 `1/1/1`（种子1–2；**含修复前 smpPromptStop**） | 19:38:23（−19） | 38:36:6（+2） | 18:21:41（−3） | 9:24:47（−15） | **84:119:117（−35/203）** | 1/1 | N 快 +37.6% |
| `ttFlagFix` 单臂 `1/0/0`（种子1–2） | 25:25:30（0） | 37:38:5（−1） | 20:26:34（−6） | 14:24:42（−10） | **96:113:111（−17/209）** | 0/0 | N 快 +21.5% |
| `smpPromptStop` 修复后单臂 `0/0/1`（种子1–2） | 28:26:26（+2） | 36:39:5（−3） | 24:21:35（+3） | 17:23:40（−6） | **105:109:106（−4/214）** | 0/0 | N 快 +23.1% |
| **`pvsFix` 单臂 `0/1/0`（种子1–4）** | 64:34:62（+30） | 74:69:17（+5） | 53:44:63（+9） | 32:45:83（−13） | **223:192:225（+31/415）** | 0/5 | N 快 +25.1% |
| 组合 `pvsFix+smpPromptStop` `0/1/1`（种子1–4） | 53:61:46（−8） | 78:75:7（+3） | 42:41:77（+1） | 38:39:83（−1） | **211:216:213（−5/427）** | 0/18 | N 快 +23.0% |
| `pvsFix` 样本外单臂 `0/1/0`（种子5–6） | 31:23:26（+8） | 37:38:5（−1） | 23:23:34（0） | 18:14:48（+4） | **109:98:113（+11/207）** | 0/7 | N 快 +28.3% |
| **定稿 `pvsFix` 单臂 6 种子合计 `0/1/0`（种子1–6，960 局）** | **95:57:88（+38）** | **111:107:22（+4）** | **76:67:97（+9）** | **50:59:131（−9）** | **332:290:338（+42/622）** | **0/12** | **N 快 +26.6%** |

判读与决策链：
1. **合并初筛为负不等于单件都负**：`1/1/1` 净 −35/203 且 NPS 更高，若只看合并结果会把三项全删。开关 isolate 后拆出了正交的 `pvsFix` 与负/中性的两项。
   同时验证了三开关全关 `0/0/0` 的 `OrderProbe` 在 48 个局面上与 `OrderProbeHead` **逐位一致**，证明隔离开关干净。
2. **`ttFlagFix` 默认关**：虽消除了伪精确值误标（语义更干净），但对战 2 种子 −17/209、无任何规则超出噪声的正向（规则3 −10/38），
   与 `pvsFix` 同开时也是拖累项之一。保留开关供后续在时间/预算赛制下重试，当前默认 `false`。
3. **`smpPromptStop` 默认关**：修复 `m_masterDone` 复位后是中性单臂（−4/214、0 超时、搜索耗时 −20%），但与 `pvsFix` 同开在相同种子 1–4 上
   把总分拉到 −5/427、规则0 从 +30 掉到 −8，且 NEW 超时从 5 次升到 **18 次**（worker 早收工后根随机打分可复用的 TT 变少，打分阶段更易触及 5s 上限）。
   按「默认组合必须无负交互」否决同开，默认 `false`（保留修复后的复位防护与白盒）。
4. **`pvsFix` 默认开**：4 种子 +31/415 后换全新种子 5、6 做样本外复现，再得 +11/207（三个独立 2 种子块 +13/+18/+11 方向一致）。
   6 种子合并 `332:290:338`（+42/622，约 1.68σ），规则0 稳定偏正（+38/152），规则1/2 非负，规则3 −9/109 在和棋 131/290 的样本内属噪声。

### 4.3 定稿 `pvsFix` 6 种子逐种子分解（`候选:HEAD:和`（决胜差））

| 种子 | 规则0 | 规则1 | 规则2 | 规则3 | 合计 |
|---|---|---|---|---|---|
| 1 | 22:8:10（+14） | 16:17:7（−1） | 13:11:16（+2） | 9:9:22（0） | 60:45:55（+15） |
| 2 | 12:10:18（+2） | 20:17:3（+3） | 10:15:15（−5） | 9:11:20（−2） | 51:53:56（−2） |
| 3 | 14:10:16（+4） | 19:16:5（+3） | 17:6:17（+11） | 5:14:21（−9） | 55:46:59（+9） |
| 4 | 16:6:18（+10） | 19:19:2（0） | 13:12:15（+1） | 9:11:20（−2） | 57:48:55（+9） |
| 5 | 19:8:13（+11） | 18:19:3（−1） | 17:11:12（+6） | 10:8:22（+2） | 64:46:50（+18） |
| 6 | 12:15:13（−3） | 19:19:2（0） | 6:12:22（−6） | 8:6:26（+2） | 45:52:63（−7） |
| **合计（1–6）** | **95:57:88（+38）** | **111:107:22（+4）** | **76:67:97（+9）** | **50:59:131（−9）** | **332:290:338（+42/622）** |

先后手分解（6 种子合并）：
- 候选执先 `198:121:161`（新:HEAD:和，决胜净 **+77**，执先决胜胜率 62.1%）；候选执后 `134:169:177`（净 −35）。
- 与 sprint4 观察到的「收益集中在执先转化」同型：本引擎先手优势本就显著，根节点/开放窗口 PVS 改善了主线的树形分配与排序稳定性，
  更容易把先手优势转化为胜势（机制解释为事后解读，结论仍以比分数据为准）。

### 4.4 确定性节点画像（非强度结论，仅记录）

`OrderProbe`（单线程、无随机、`depth=10`、`dynamicDepth` 默认开故中局实际 d12、`qStrict=1 ttShallow=1`、`pvsFix` 开、其余两开关关）对比 `OrderProbeHead`：

| 局面组（各 4 规则 × 6 局面） | 总节点 WORK vs HEAD | 3 次平均总耗时 WORK vs HEAD |
|---|---|---|
| 开局（warmPlies=6） | 6,757,720 vs 6,021,278（+12.2%） | 564ms vs 550ms（+2.4%，噪声） |
| 中局（warmPlies=24，实际 d12） | 2,532,332 vs 2,420,640（+4.6%） | 93ms vs 122ms（−23.8%） |

`pvsFix` 在固定 d10 下略增节点（零宽试探失败重搜的代价），但配合批 A 的单节点提速，等深实测耗时下降且 A/B 强度为正。

## 5. 定稿配置、测试与复现

### 5.1 定稿默认值

- `SearchOptions`：`pvsFix = true`（新默认开），`ttFlagFix = false`（默认关）、`smpPromptStop = false`（默认关）；
  其余一律沿用原默认（`pvSearch=true`、`lateMoveReductions=true`、`lmrFullWindowVerification=true`、`ttMoveFromShallow=true`、
  `quiescenceStrictCapture=true`、`dynamicDepth=true`、`randomness=1`、`randomGap=16`、`randomPlies=10`、评估权重表不变）。
- GUI / Console 不额外传这三项时直接继承上述引擎默认；思考层数设定（GUI 默认 depth 10、中局 `dynamicDepth` +2、限时 5s 上限）完全未动。

### 5.2 回归状态（定稿后实测）

- `Run-All-RegressionTests.ps1`（4 规则白盒 + 6 项黑盒）PASS；Release `RuleHarness 0..3` PASS。
- `EvalProbe`（默认 120 局/配置）全部一致；`SearchRegression`（A–G 全节）PASS。
- Console `selfcheck`（4 规则、逐节点增量哈希校验）PASS。
- 三开关全关 `OrderProbe` 与 `OrderProbeHead` 48 局面逐位一致。

### 5.3 复现命令

```bat
cd benchmark
build_tools.bat

rem 标准协议单规则跑法（gamesPerSide=20 depth=10 seed=<1..6> threads=8 timeMs=5000 plyLimit=80）
rem 第 19、20 位 qStrict/ttShallow 显式传 1 1；第 21..23 位 ttFlagFix/pvsFix/smpPromptStop
bin\VsHeadCode.exe 20 10 1 8 5000 80 0 0 1 1 0 0 1 0 1 0 -1 1 1 1 0 1 0
bin\VsHeadCode.exe 20 10 1 8 5000 80 2 2 1 1 0 0 1 0 1 0 -1 1 1 1 0 1 0
rem ... 种子 2..6 同理；省略 21..23 位也等价（默认即 0/1/0）

rem 关闭 PVS 修正复现旧行为（基线等价）：第 22 位传 0
bin\VsHeadCode.exe 20 10 1 8 5000 80 0 3 1 1 0 0 1 0 1 0 -1 1 1 1 0 0 0
```

## 6. 本地数据与事件记录

- 按仓库惯例，`*.log` 与中间探测文件不入 git，本地保留在 `benchmark/results/fixeddepth_2026-12/`：
  - `merged_b/`（初筛三合一 `1/1/1`，含修复前 `smpPromptStop`）
  - `isolate_ttflag/`（`ttFlagFix` 单臂）、`isolate_smpstop_buggy_old/`（修复前 `smpPromptStop` 早停存档，非有效臂）
  - `smpstop_fixed/`（修复后 `smpPromptStop` 单臂）、`isolate_pvs/` + `pvs_s34/`（`pvsFix` 种子1–4）
  - `combined_pvs_smp_seed*_rule*.log`（`pvsFix+smpPromptStop` 种子1–4）
  - `pvs_s56/`（`pvsFix` 种子5–6，其中 `seed6_rule1` 为重跑后的干净记录）
- **休眠中断记录**：种子 6 首跑 `rule=1` 时电脑休眠约 15.7 小时，恢复后该文件 HEAD 计时包含休眠时长并多记 1 次超时。
  已将原文件备份（本地）并**在同一机器空闲条件下完整重跑 `seed6_rule1`**（65s，`rc=0`），上表所有 `pvsFix` 6 种子统计均基于干净重跑后的日志
  （最终 `timeout H=0`）。`smpPromptStop` 早期惨败日志属于已修复的 `m_masterDone` 泄漏 bug，已在正文明确区分，未混入有效 isolate 结论。
