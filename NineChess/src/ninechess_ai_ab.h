/****************************************************************************
** NineChess - Alpha-Beta AI
** 基于 Alpha-Beta 剪枝、置换表和对称局面归一化的 AI 搜索器
****************************************************************************/

#pragma once

#include "ninechess.h"
#include "ninechess_symmetry.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

class NineChess_AI_AB
{
public:
    // ==================== 公共配置 ====================

    // 置换表哈希模式（对称规范化实验开关）。
    // 实测结论：对称规范化收益集中在开局（开局 canonical 比普通哈希快 2.3 倍），
    // 中局对称破缺后无复用收益，而每节点 16 视角 canonical 哈希会让 NPS 下降约 4 倍。
    // 因此默认只在开局节点规范化，中局回退普通哈希。
    enum class HashMode : uint32_t {
        Plain = 0,             // 普通哈希：无对称规范化，中局 NPS 最优
        OpeningCanonical = 1,  // 仅开局节点用 canonical，根节点按对称类分组（默认）
        FullCanonical = 2      // 全部节点用 canonical（旧行为，16 视角 × 每节点 2 次）
    };

    // 按当前 CPU 逻辑核心数推导合适的默认搜索线程数：
    // >=5 核时给系统/界面保留 2 核，<=4 核时保留 1 核，8~16 线程以上收益递减故封顶 16，
    // 查询失败时保守返回 4。GUI 与 Console 的缺省线程数都来自这里。
    static uint32_t defaultThreadCount();

    // 按规则的评估权重表：一份结构收拢全部评估魔数，四套规则各占一行，
    // 调参战役（tests/Run-MatchBattery.ps1）按行独立进行，互不干扰。
    // 修改任何数值都会改变评估结果；新增评估项应同步在此表加列。
    // 结构默认见 ninechess_ai_ab.cpp 的 s_evalWeightsPerRule（2026-09-15 起按规则差异化）。
    //
    // 2026-10：前 10 列默认值改为与"规则 0 生产行"一致；后 3 列的结构默认值仍是 0，
    // 但生产表行里规则 0/1/3 的 forkThreat=180、stalematePressure=400（规则2 两者皆 0），
    // 所以这里只是"未覆盖时的安全基线"，不是各规则的实际取值——实际取值只看
    // s_evalWeightsPerRule（AI_ALPHABETA.md §2.5）。
    // 旧默认（120/48/96/24…）与表值脱节，任何只改几列的 useCustomWeights 行都会
    // 悄悄带回另一套基线（与 evalab_*/CORRECTION.md 记录的事故同型）。改表行时请同步这里。
    struct EvalWeights {
        int32_t openingMaterial = 128;   // 开局：在盘子差
        int32_t openingInHand = 160;     // 开局：手牌差（含"在盘可被提、手牌安全"的节拍溢价）
        int32_t openingMill = 180;       // 开局：可提三连（规则2 编号登记下恒0，表中为0）
        int32_t openingOpenMill = 64;    // 开局：活二
        int32_t midMaterial = 128;       // 中局：在盘子差
        int32_t midMill = 180;           // 中局：可提三连（规则2 编号登记下恒0，表中为0）
        int32_t midOpenMill = 64;        // 中局：活二
        int32_t midMobility = 10;        // 中局：机动性
        int32_t captureOpening = 160;   // 提子阶段（开局）每个待提子
        int32_t captureMid = 180;       // 提子阶段（中局）每个待提子
                                        // （2026-10 冲刺1 曾改 128/128"与在盘同价"，
                                        // 其 A/B 验证被实证净负的 MDP 污染，
                                        // 冲刺2 回退 2026-09 表值；再改须按新对战规范单变量重测）
        int32_t forkThreat = 0;          // 双三连威胁：≥2 个互不相同成三点的额外加分
                                         // （成三点数每多 1 个加一份；同点双活二不算；
                                         // 表默认 0，A/B 实测 ft=80 偏负）
        int32_t stalematePressure = 0;   // 被闷杀压力：中局对手机动性 ≤3 时每少一步的加分
                                         // （规则0 表默认 20，两轮 A/B 为正；其余规则 0。
                                         // 规则3 试 20 不显著，规则1 试 20 偏负）
        int32_t millSafety = 0;          // 封闭三连保护：处于己方（当前）三连中的棋子数差
                                         // 的加分。三连中的子按规则不可被提（除非全在三连）。
                                         // （表默认 0；2026-09-15 曾试 16/32，A/B 偏负已回退）
    };

    // 搜索配置。setOptions() 修改后，对后续每次搜索生效。
    struct SearchOptions {
        int64_t timeLimitMs = 0;    // 每次搜索的时间预算；0 = 不限时（纯深度）
        uint32_t threads = defaultThreadCount(); // 并行线程数（>=1；Lazy SMP）
        uint32_t randomness = 1;    // 根节点随机开关：0 = 纯最优；>0 = 启用。
                                     // 数值大小无区别（引擎只判断 >0），
                                     // 习惯取 1；彻底关闭请置 0。
        int32_t randomGap = 16;    // 随机候选集与最优的分差阈值（估值单位）；
                                   // 分差 ≤ 该值的走法进入随机候选（2026-09-14 起为闭区间，
                                   // 旧实现为严格小于，分差恰等于阈值的招法曾被漏掉）。
        int32_t randomGapMid = 0;  // 全程层（randomPlies 之后）的分差阈值；0 = 仅精确同分
                                   // （2026-10 起为默认）。>0 时中局/残局也把"得分接近"的
                                   // 走法纳入随机候选（组间 softmax、组内均匀）。
                                   // 历史上全程 gap 随机（randomPlies=0，gap 30/60）在规则0
                                   // 0:24 惨败，故只提供小值档（建议 ≤8）并须 A/B 验证。
        int32_t randomPlies = 10;  // 根随机的两层策略分界（2026-10 重构）：
                                    // 前 N 条命令内 = 开局层，候选为"根方视角分差 ≤ gap"
                                    // 的走法（softmax 加权），是多样性的主力；
                                    // 之后 = 全程层，候选收窄为**精确同分**的走法
                                    // （含对称等价局面下的等价着法）均匀随机——零强度损失，
                                    // 保证等价局面上不会永远落子在同一处。
                                    // 0 = 全程按 gap 窗口随机（旧版行为，强度代价大，
                                    // 规则0 对 HEAD 0:24 惨败后弃用为默认）。
        bool randomTieLayer = true;     // 全程"精确同分随机"层开关（A/B 用）；
                                        // false = 超过 randomPlies 后恢复纯最优（旧版行为）。
        bool randomTieAcrossGroups = true;
                                        // 全程同分层是否跨等价类抽签（2026-10 新增，默认开=旧行为）：
                                        // true = 所有精确同分走法均匀随机；
                                        // false = 只在"最优值且互为等价"的组内均匀随机。
                                        // 实测两规则响应相反：规则1 −9→+11（40 局），
                                        // 规则3 −19/46（两种子）而旧行为 +1/47 → 净负，
                                        // 保持 true；开关留给按规则单独实验。
        bool rootPvOrdering = true;     // 根节点 PV 排序（上一迭代根走法分数排序，2026-10
                                        // sprint1 引入）；false = 退回纯静态序（A/B 用）。
        HashMode hashMode = HashMode::OpeningCanonical;
        uint64_t seed = 0;          // 随机种子；0 = 每次随机
        int32_t pointValueWeight = 16;  // 点位结构价值权重；0 = 关闭（A/B 用）
        bool aspirationWindows = true;  // 根窗口随上一迭代估值收窄，失败时渐进放宽重搜
        int32_t repetitionPenalty = 40; // 搜索内 2~8 层重复局面的惩罚分；0 = 关闭
        int32_t repetitionLeadScale = 0;
                                        // 领先时的重复惩罚加权（2026-10，0 = 关）：
                                        // 重复节点的罚分 = clamp(repetitionPenalty +
                                        // 轮走方静态估值/4, 0, 本值)。领先方重复代价更大，
                                        // 落后方重复几乎不罚（下限 0）。上限建议 300~600。
        int32_t flyingMobilityWhenBehind = -1;
                                        // 飞子方机动性折减（2026-10，-1 = 关；千分比，
                                        // 如 667 = 折为 2/3）：仅当飞子方总子力不占优时生效，
                                        // 抑制"故意掉到 3 子换飞子"的估值诱导（规则3）。
        bool parallelRootScoring = true;
                                        // 根随机层并行（2026-10，默认开）：精确打分阶段的
                                        // 各等价组代表搜索用独立 SearchContext 并行执行
                                        // （TT 仍共享、分片加锁）。只并行"组代表搜索"，
                                        // 最优组重推必须先行（各组窗口以它的精确值为基准）。
                                        // 规则2 实测：分数噪声内持平（10:11:19），
                                        // 但超时 8→0、总搜索耗时 263s→143s。A/B 用开关。
        bool quiescenceSearch = true;   // 深度 0 时展开“形成三连/提子”的静默搜索
        bool quiescenceStrictCapture = true;
                                        // 静默搜索强制提子节点语义（2026-10 定稿默认 true）：
                                        // true = 走子成三后的强制提子节点不做 stand-pat
                                        // （旧实现先按静态评估截断，等价于允许“不提子”的
                                        // 非法停着）；该节点必须展开实际提子走法，
                                        // 仅在无合法提子时回退静态评估。
                                        // 语义正确性由 SearchRegression 白盒比对定稿（旧行为
                                        // 8/8 用例暴露差异）；强度 320 局两种子 +8/194 决胜
                                        // （全规则噪声内、零超时）= 中性，按正确性采纳。
        bool ttMoveFromShallow = true;  // 浅层置换表条目的排序复用（2026-10 定稿默认 true）：
                                        // true = storedDepth < 请求深度的条目仍解出最佳走法
                                        // 作排序提示（迭代加深下上一轮 d-1 的最优走法正是
                                        // 当前 d 最需要的排序信息）；分值复用/窗口收紧/截断
                                        // 仍要求深度足够，浅条目不刷新代数、不计入 ttHits。
                                        // 强度 320 局两种子 +34/204 决胜（方向一致、四规则
                                        // 合并全非负、零超时）；节点规则2 −38%（规则1 反升，
                                        // 只影响耗时）。false = 旧行为（A/B 孔位保留）。
        bool dynamicDepth = true;       // 中局根局面在指定深度上追加 2 层：
                                        // 中局分支数远小于开局，等深度下耗时差百倍，
                                        // 追加层数可把时间预算用在更难的中局上；0 关闭。
        int32_t winPressureWeight = 150; // 胜利临近压力分：对手总子数（在盘+手牌）逼近
                                        // 判负线时每逼近 1 子加一份压力分，促使优势方
                                        // 主动转化而不是磨到步数上限；0 = 关闭（A/B 用）。
                                        // 实测 60 局对抗 8:2 压制关闭方，且后手 8 连胜。
        bool pvSearch = true;           // PVS：非首走法先以零宽窗口试探，失败高再重搜；
                                        // 实测开局节点数 -28%（走法排序质量决定收益），中局收益小。
        bool forcedExtension = true;    // 强制提子延伸：走子成三后走子方被迫提子，该强制
                                        // 节点深度不减 1（提子链有界：盘面子数单调递减），
                                        // 让战术交换在主搜索内算清而不是留给静默搜索。
                                        // 只在浅层（depth <= 2）延伸，避免深层节点膨胀。
        bool lmrFullWindowVerification = true;
                                        // LMR 复验窗口（2026-10 简化）：true = 减搜后
                                        // 触发复验时直接用全窗口 (alpha, beta) 全深搜索，
                                        // 并跳过随后的 PVS 全窗重搜（原先为"全深零宽复验
                                        // + 全深全窗重搜"两次遍历）；false = 旧行为。
                                        // 只合并遍历次数，不改变 minimizer 侧
                                        // "对已拒绝走法做全深复验"的保险语义。
                                        // A/B 开关（VsHeadCode 的 newLmr）。
        bool ttFlagFix = false;         // 入库 flag 窗口修正（2026-12 固定层数批 B，默认关）：
                                        // true = 以 probeTransposition 收紧后的本轮实际搜索窗口
                                        // 判定 EXACT/UPPER/LOWER；false = 旧行为（用探表前窗口，
                                        // 会把收紧窗口内的 fail-low/high 界值误标为 TT_EXACT）。
                                        // 单臂 A/B -17/209 无正向故默认关；白盒验证旧行为 22/247 误标。
                                        // A/B 隔离孔位：VsHeadCode 第 21 参数 / OrderProbe 第 11 参数。
        bool pvsFix = true;             // PVS 覆盖修正（2026-12 固定层数批 B，默认开）：
                                        // true = 非根 PVS 允许单侧无穷边界（alpha+1 < beta 即试探），
                                        // 且根节点非首走法先零宽试探、落回 (alpha,beta) 再全窗重搜；
                                        // false = 旧行为（双侧有限窗口才做非根 PVS，根节点全窗搜）。
                                        // 不影响 LMR 重搜触发 value > alpha（保持不变）。
                                        // 6 种子 960 局 A/B +42/622 决胜（规则0 +38/152），默认开。
                                        // A/B 隔离孔位：VsHeadCode 第 22 参数 / OrderProbe 第 12 参数。
        bool smpPromptStop = false;     // Lazy SMP 及时收尾（2026-12 固定层数批 B，默认关）：
                                        // true = worker 在节点节流检查/根节点循环/静默中同步检查
                                        // m_masterDone，主线程完成后立即停止必然不被采用的尾活；
                                        // false = 旧行为（仅迭代边界检查）。单线程恒无影响。
                                        // 单臂中性（-4/214）但与 pvsFix 同开 -5/427、超时升高，默认关。
                                        // A/B 隔离孔位：VsHeadCode 第 23 参数。
        bool lateMoveReductions = true; // LMR：排序靠后（i >= 4）、深度 >= 3 的静默走法
                                        // （不成三、非提子、无 TT/杀手/高历史加成）
                                        // 先减 1~2 层试探，失败高再恢复全深重搜。
                                        // 开局分支 ~24、中局 ~8-10，是 PVS 之后的主要节点收益来源。
                                        // 重搜触发两侧同为 value > alpha：本游戏的 tempo 敏感
                                        // 局面里浅层减搜 fail-high 系统性乐观，minimizer 对
                                        // "被拒"走法的全深度复验是强度保险——对战实证定稿，
                                        // 改"对称"语义会溃败（AI_ALPHABETA.md §1.4、sprint2 报告）。
        int32_t stalematePressureWeight = -1; // 被闷杀压力覆盖值；<0 = 用规则权重表默认值
                                              // （vs 命令的 sp 参数 A/B 用）。
        int32_t forkThreatWeight = -1;        // 双三连威胁覆盖值；<0 = 用规则权重表默认值
                                              // （vs 命令的 ft 参数 A/B 用）。
        int32_t millSafetyWeight = -1;        // 封闭三连保护覆盖值；<0 = 用规则权重表默认值
                                              // （vs 命令的 ms 参数 A/B 用）。
        bool taperedEval = false;             // 连续博弈阶段：开局/中局权重按“剩余手牌比例”
                                              // 线性插值，消除摆子结束时的估值跳变；
                                              // false = 保留原有的硬切换（vs 命令的 tp 参数 A/B 用）。
        int32_t stepsRemainingHint = 0;       // 剩余步数提示（限步赛制下由控制层传入；
                                              // 模型层不感知限步）。>0 时评估对子力领先方
                                              // 随步数耗尽逐层加急迫分，推动优势转化，
                                              // 缓解“磨到步数上限平局”；0 = 关闭。
        // 调参/实验用：true 时以 weights 整行覆盖规则权重表（tune 命令用）。
        bool useCustomWeights = false;
        EvalWeights weights{};
    };

    // 搜索统计（原子计数，多线程搜索结束时汇总）。
    struct SearchStats {
        std::atomic<uint64_t> nodes{0};
        std::atomic<uint64_t> ttProbes{0};
        std::atomic<uint64_t> ttHits{0};
        std::atomic<uint64_t> ttStores{0};
        std::atomic<uint64_t> betaCutoffs{0};
        std::atomic<uint64_t> repetitionHits{0};
    };

    // 构造一个空的 AI；真正搜索前需要先调用 setChess() 注入局面。
    NineChess_AI_AB();

    // 默认析构即可，AI 不拥有需要手工释放的外部资源。
    ~NineChess_AI_AB() = default;

    // 设置待搜索的根局面，并重置本轮搜索的内部状态。
    void setChess(const NineChess& chess);

    // 设置搜索配置。
    void setOptions(const SearchOptions& options) { m_options = options; }
    const SearchOptions& getOptions() const { return m_options; }

    // 请求搜索尽快中止；供外部线程或控制层发出停止信号。
    // 多线程模式下所有工作线程都会检查该标志。
    void quit() { m_requiredQuit.store(true); }

    // 以给定深度执行迭代加深 Alpha-Beta 搜索，返回最终估值。
    // 搜索到请求深度即止；若配置了 timeLimitMs，时间预算只作为
    // 超时中断的上限，中断时保留最后一次完整算完的迭代结果作为 bestMove()。
    // 若配置了 threads > 1，采用 Lazy SMP 并行搜索。
    int alphaBetaPruning(int depth);

    // 返回当前搜索得到的最佳着法文本。
    const char* bestMove();

    // 把最近一次搜索的统计写入 out（SearchStats 含原子成员，不可按值拷贝）。
    void snapshotStats(SearchStats& out) const;

    // 最近一次搜索的完成深度 / 估值 / 耗时。
    int getLastCompletedDepth() const { return m_lastCompletedDepth; }
    int getLastCompletedValue() const { return m_lastCompletedValue; }
    int64_t getLastSearchTimeMs() const { return m_lastSearchTimeMs; }

    // 清空本实例置换表（自对弈 / A/B 实验隔离用；先手/后手实例互不影响）。
    void clearTranspositionTable();

    // 最近一次完成迭代的根走法分数文本（每行 "命令 = 分数"）。
    // 未启用随机时，非最优走法的分数可能是边界值而非精确值，仅供诊断；
    // 启用随机后，列出的是精确打分阶段的候选集及其精确分数。
    std::string rootScoresText() const;

    // 打开增量哈希累加器的逐节点校验（selfcheck 命令用）。
    // 开启后每次搜索若发现累加器与全量重算不一致，会立即中止搜索，
    // 并可通过 lastHashVerifyFailed() 查询。
    void setHashVerification(bool enabled) { m_verifyHashAccum = enabled; }

    // 最近一次搜索中增量哈希校验是否失败。
    bool lastHashVerifyFailed() const { return m_hashVerifyFailed; }

    // 读取某规则的评估权重表行（tune 命令读取基线用）。
    static const EvalWeights& tableWeights(uint32_t ruleIndex)
    {
        return s_evalWeightsPerRule[ruleIndex];
    }

private:
    // AI 内部统一使用的走法类别。
    enum MoveType : uint8_t {
        MOVE_NONE = 0,    // 空走法，占位用。
        MOVE_PLACE = 1,   // 落子，包含开局摆子和某些“单点命令”。
        MOVE_SHIFT = 2,   // 走子，从 from 移到 to。
        MOVE_CAPTURE = 3  // 提子，只使用 to 记录目标点位。
    };

    struct Move {
        // 当前走法的类别。
        MoveType type = MOVE_NONE;

        // MOVE_SHIFT 的起点；其它类型通常为 -1。
        int8_t from = -1;

        // 落点或提子目标点位。
        int8_t to = -1;

        // 用于排序的分值。
        // 走法生成时先写入静态启发分；orderMoves 会把它改写成
        // “静态分 + TT/杀手/历史加成”的完整排序键（int32 足够容纳全部加成），
        // 从而排序时直接比较该字段，orderKey 每个走法只计算一次。
        int32_t order = 0;
    };

    struct MoveList {
        // 单个节点允许生成的最大走法数；超过后直接截断。
        // 上界推导：canFly 仅在 onBoard <= minPiecesToSurvive（=3）时成立，
        // 飞子最多 3 × 21 = 63 步；非飞中局每子最多 4 个邻接点，最多 12 × 4 = 48 步；
        // 开局摆子最多 24 步，提子最多 12 步。故所有规则/阶段合法走法数 ≤ 63，
        // 64 足够且与原逻辑走法顺序完全一致（原本走法数也从不超过 63）。
        static constexpr size_t MAX_COUNT = 64;

        // 走法缓存数组。
        std::array<Move, MAX_COUNT> moves = {};

        // 当前实际存放的走法数量。
        size_t count = 0;
    };

    struct Snapshot {
        // 搜索中 applyMove() 会直接改写工作局面，回溯时恢复这份最小快照。
        // 注意：这里刻意不拷贝整个 ChessData —— 编号规则的 millHistory 是
        // std::vector，整体拷贝会让每个搜索节点引入两次堆分配。
        // 搜索期间 millHistory 只会被 addNewMills() 追加（见 ninechess.cpp），
        // 因此记录进入节点时的长度、回溯时 resize 回去即可，无需拷贝内容。

        // 打包状态（阶段/动作/轮次/手牌/待提子）。
        uint32_t status = 0;

        // 三个主位棋盘。
        uint32_t player1Board = 0;
        uint32_t player2Board = 0;
        uint32_t forbiddenBoard = 0;

        // 编号位棋盘（仅编号规则使用）。
        uint32_t numberBoards[NUMBERED_PIECE_COUNT] = {};

        // 走子执行前的历史三连表长度（回滚追加用）。
        size_t millHistorySize = 0;

        // 走子执行前的 hard 哈希增量累加器（仅编号规则使用），
        // 回溯时整体恢复，保证与局面快照严格同步。
        uint64_t hardLayerAccum = 0;
        uint64_t hardHistoryAccum = 0;

        // 走法执行前的胜者缓存。
        NineChess::Players winner = NOBODY;

        // 走法执行前的当前选中点位。
        int32_t selectedPos = -1;
    };

    // 置换表分片：哈希低位路由到分片，各分片独立加锁。
    // 每个分片是定长桶数组，每桶 2 槽（开地址）：
    // - 相比 unordered_map，省掉每节点的堆分配/查找开销与
    //   旧版"分片满时全量扫描 + 排序清理"造成的搜索中途打嗝；
    // - 键在进入置换表前统一做 mix64 雪崩（见 makeSearchHash），
    //   否则 lite 哈希的稠密位展开会让结构相近的局面挤进同一槽位；
    // - 冲突时按"世代老化 > 深度优先"替换，语义与旧版单键覆盖策略一致。
    struct TTStore {
        static constexpr size_t SHARD_COUNT = 256;

        // 每分片桶数（2048 桶 × 2 槽 × 256 分片 = 1M 条，16MB）。
        // 2026-10 曾试扩容 8192 桶（4M 条/64MB）：等权消融节点 −26%，未做强度
        // A/B 即撤回，暂维持 1M；扩容列为后续实验项（须先 isolate 再按规范对战）。
        static constexpr size_t BUCKET_COUNT = 2048;
        static constexpr size_t BUCKET_SLOTS = 2;
        static_assert((BUCKET_COUNT & (BUCKET_COUNT - 1)) == 0,
            "BUCKET_COUNT must be power of 2");

        // 槽位（16 字节）：key + 两个打包字。
        // 旧布局为 key + 逐字段条目（实际占 24 字节），压缩后
        // 每桶 2 槽恰好 32 字节，正好对齐缓存行。
        // metaA：value(16) | flag(2) | moveType(2) | from(5) | to(5)
        // metaB：depth(8) | generation(16)
        // from/to 存“值 + 1”（0 表示无），与 Move 的 from=-1 语义区分。
        struct TTSlot {
            // 槽位键；0 表示空槽（真实哈希为 0 的概率 2^-64，视作可随时覆盖）。
            uint64_t key = 0;

            // 打包字段 A：估值 / 条目类型 / 最佳走法。
            uint32_t metaA = 0;

            // 打包字段 B：深度 / 世代号。
            uint32_t metaB = 0;
        };

        // ---- 打包位布局常量 ----
        static constexpr uint32_t TT_FLAG_SHIFT = 16;
        static constexpr uint32_t TT_TYPE_SHIFT = 18;
        static constexpr uint32_t TT_FROM_SHIFT = 20;
        static constexpr uint32_t TT_TO_SHIFT = 25;
        static constexpr uint32_t TT_GEN_SHIFT = 8;
        static constexpr uint32_t TT_GEN_MASK = 0x00ffff00u;

        struct TTBucket {
            std::array<TTSlot, BUCKET_SLOTS> slotArray;
        };

        struct Shard {
            std::mutex mutex;
            std::array<TTBucket, BUCKET_COUNT> buckets;
        };

        std::array<Shard, SHARD_COUNT> shards;

        // 世代号用的小锁（与分片锁不存在嵌套顺序）。
        std::mutex metaMutex;

        // 当前规则置换表所在的"世代号"。
        uint32_t generation = 0;
    };

    // 镜像、内外翻转和离散旋转组合后共有 16 种等价视角
    // （SymmetryVariant 与变换表见 ninechess_symmetry.h，AI 与开局库共用）。

    // 置换表条目标记：精确值。
    static constexpr uint8_t TT_EXACT = 0;

    // 置换表条目标记：下界。
    static constexpr uint8_t TT_LOWER = 1;

    // 置换表条目标记：上界。
    static constexpr uint8_t TT_UPPER = 2;

    // 必胜/必败分值的基准值。
    static constexpr int WIN_SCORE = 30000;

    // Alpha-Beta 使用的正负无穷边界。
    static constexpr int INF_SCORE = 32000;

    // 搜索最大深度上限，同时约束杀手走法表大小。
    static constexpr int kMaxPly = 64;

    // 重复检测只在浅层进行：深层节点数量巨大，逐个计算普通哈希
    // （编号规则下是 hard hash）会显著拖慢搜索，而重复主要影响浅层计划。
    static constexpr int kRepetitionMaxPly = 10;

    // 静默搜索的最大链深（提子链有界：盘面子数单调递减）。
    static constexpr int kMaxQuiescenceDepth = 12;

    // 单线程本地统计（非原子；Lazy SMP 下每个 SearchContext 线程独占，
    // 避免热路径上的原子加锁开销，搜索结束时统一汇总到类级 m_stats）。
    struct LocalStats {
        uint64_t nodes = 0;
        uint64_t ttProbes = 0;
        uint64_t ttHits = 0;
        uint64_t ttStores = 0;
        uint64_t betaCutoffs = 0;
        uint64_t repetitionHits = 0;
    };

    // 单线程搜索上下文；Lazy SMP 下每个工作线程一份，
    // 避免各线程在类成员上互相踩踏。
    struct SearchContext {
        // 递归搜索过程中实际被 applyMove()/undoMove() 改写的工作局面。
        NineChess board;

        // 本线程统计（非原子；搜索结束时汇总到类级 m_stats）。
        LocalStats stats;

        // 杀手走法：每层最多 2 个，仅记录非提子走法。
        std::array<std::array<Move, 2>, kMaxPly> killers = {};

        // 历史启发表：[来源点+1][目标点]，来源点 -1（落子）映射到 0。
        std::array<std::array<int32_t, BOARD_SIZE>, BOARD_SIZE + 1> history = {};

        // 时间检查节流计数器（每 1024 个节点检查一次）。
        uint32_t nodeCounterForTime = 0;

        // 当前这一层迭代是否被中途打断。
        bool iterationAborted = false;

        // 最近一次完整算完的迭代深度。
        int lastCompletedDepth = 0;

        // 最近一次完整算完的迭代估值。
        int lastCompletedValue = 0;

        // 迭代结束后对外公布的最佳走法。
        Move bestMove = {};

        // 当前迭代临时得到的最佳走法。
        Move iterationBestMove = {};

        // 最佳走法对应的命令行文本。
        std::string bestMoveText;

        // 最近一次完整迭代的根走法分数。
        std::vector<std::pair<Move, int>> rootScores;

        // 当前迭代临时收集的根走法分数。
        std::vector<std::pair<Move, int>> iterationRootScores;

        // 本搜索线各层的局面普通哈希（重复检测用，仅浅层写入）。
        // 下标 0 在每次迭代开始时播种为根局面哈希，
        // 使“走法循环转回根局面”也能被 back=2/4/6/8 的常规比较捕获。
        std::array<uint64_t, kMaxPly> positionHistory = {};

        // 根局面之前的真实对局历史哈希（倒序不要求，按下标 0..count-1 为时间序）。
        // 末位（count-1）即根局面。搜索浅层的重复检测除比较搜索线内哈希外，
        // 还会比较这份轨迹，让引擎避开真实对局中已经出现过的循环
        // （否则只能看见搜索路径内的重复，跨搜索边界的互磨检测不到）。
        std::array<uint64_t, kRepetitionMaxPly + 2> realTrail = {};

        // realTrail 中的有效条目数。
        int realTrailCount = 0;

        // 编号规则的历史三连快速查表：MillKey 全空间（16 bit）的出现计数。
        // applyMove 对追加项 ++、undoMove 对回退项 --、局面整体重置时全量重建，
        // 让估值/排序热路径用 O(1) 查表替代 NineChess::hasMillKey 的线性扫描
        // （九连棋中局历史三连可达数十条，每叶子每成三线扫一遍是可观的常数）。
        // lite 规则 millHistory 恒空、查表永不发生，无需维护。
        std::array<uint8_t, 1u << 16> millKeySeen = {};

        // 编号规则 hard 哈希的增量累加器：
        // hardHashLayerTerm 的 XOR 累加（9 层）与 hardHashHistoryTerm 的 XOR 累加。
        // lite 规则不使用（保持为 0）。makePlainHash 用它与重算的 lite 部分合成
        // 与 getHashHard() 逐位一致的结果，免去每节点全量重算 9 层 + 历史表。
        uint64_t hardLayerAccum = 0;
        uint64_t hardHistoryAccum = 0;

        // 增量哈希节流校验计数器（每 2048 个节点全量比对一次）。
        uint32_t hashVerifyCounter = 0;

        // 任一节点校验失败时置位（搜索会立即中止）。
        bool hashVerifyFailed = false;
    };

private:
    // ==================== 搜索调度 ====================

    // 在给定上下文上执行完整迭代加深流程。
    // isMaster 为 false 时（工作线程）还会检查主线程完成标志。
    void runIterativeDeepening(SearchContext& ctx, int depth, bool isMaster);

    // 工作线程入口。
    void runWorkerSearch(SearchContext* ctx, int depth);

    // 把某个上下文的结果发布到类级对外接口。
    void publishResults(SearchContext& ctx, int64_t startTime);

    // 把全部上下文的统计汇总到类级 m_stats。
    void aggregateStats(const SearchContext* contexts, size_t count);

    // 根节点随机选择：
    // 对除已知最优外的每个根走法，用窗口 [best-gap, +INF] 重新精确打分，
    // 失败低（真实值 <= best-gap）的走法被排除；候选集内按 softmax 加权随机。
    // 该窗口下不可能失败高（beta=INF），因此候选走法的分数全部是精确值。
    void applyExactRootScoring(SearchContext& ctx);

    // 根节点搜索：除了求值，还负责记录“本层迭代的最佳着法”。
    // alpha/beta 由调用方传入（迭代加深的 aspiration 窗口或全窗口）。
    int searchRoot(SearchContext& ctx, int depth, int alpha, int beta);

    // 常规 Alpha-Beta 递归搜索。
    int search(SearchContext& ctx, int depth, int alpha, int beta, int ply);

    // 静默搜索：深度 0 时只展开“能形成新三连”的走法与强制提子，
    // 减轻地平线效应；qdepth 用于限制链长。
    int quiescence(SearchContext& ctx, int alpha, int beta, int ply, int qdepth);

    // 对非终局局面进行静态评估。
    int evaluate(SearchContext& ctx, int ply) const;

    // 同上，但额外输出双方的机动性计数（仅中局阶段非零）。
    // 浅层剪枝需要用它做“困毙/被闷”守卫，避免在低机动局面误剪。
    int evaluate(SearchContext& ctx, int ply, int& outMobility1, int& outMobility2) const;

    // 对终局局面进行评估，通常直接给出胜负分。
    int evaluateTerminal(SearchContext& ctx, int ply) const;

    // ==================== 走法生成 ====================

    // 按当前局面阶段统一生成合法走法列表。
    void generateMoves(SearchContext& ctx, MoveList& list) const;

    // 静默搜索专用：只生成“能形成新三连”的落子/走子，或提子阶段的全部提子。
    // 与旧实现“全量生成再按成三过滤”逐条等价（同样的遍历顺序与成三判定），
    // 但完全跳过静态启发打分（静默搜索不排序落子/走子，打分是纯浪费）。
    void generateTacticalMoves(SearchContext& ctx, MoveList& list) const;

    // generateTacticalMoves 的中局子步骤：从 fromPos 出发只收“移过去即成三”的落点。
    void appendMillFormingShifts(SearchContext& ctx, MoveList& list, int32_t fromPos) const;

    // 生成开局摆子阶段的落子走法。
    void generateOpeningMoves(SearchContext& ctx, MoveList& list) const;

    // 生成中局“待选子”状态下的所有可走子。
    void generateMidMoves(SearchContext& ctx, MoveList& list) const;

    // 从指定起点生成后续可落到的目标点位。
    void generateMovesFromSelected(SearchContext& ctx, MoveList& list, int32_t fromPos) const;

    // 生成当前提子阶段允许的全部提子走法。
    void generateCaptureMoves(SearchContext& ctx, MoveList& list) const;

    // ==================== 走法排序 ====================

    // 按动态排序键对走法排序；根节点额外优先沿用上一层最优着法，
    // 并（在 canonical 模式下）按对称等价类分组，使同类走法相邻。
    // prevScores（可空）：上一迭代的根走法分数（P1 视角），根节点据此做 PV 排序。
    // 只看分数排序、不参与选择，因此与根节点随机性不冲突（随机在打分后独立进行）。
    void orderMoves(SearchContext& ctx, MoveList& list, bool isRoot,
        const Move& ttMove, int ply,
        const std::vector<std::pair<Move, int>>* prevScores = nullptr) const;

    // 计算单个走法的完整排序键（静态启发 + TT 走法/杀手/历史加成）。
    // 每个走法只调用一次，结果写回 move.order，排序阶段纯整数比较。
    int32_t orderKey(SearchContext& ctx, const Move& move, bool isRoot,
        const Move& ttMove, int ply) const;

    // 历史启发表加成（按来源点+目标点累计的剪枝贡献）。
    int moveHistoryBonus(SearchContext& ctx, const Move& move) const;

    // 把走法映射到对称等价类（对 16 个视角的 (type, from, to) 取最小）。
    // 仅用于根节点分组排序，开销是 16 次查表，与局面哈希无关。
    uint64_t canonicalMoveKey(const Move& move) const;

    // 为落子/走子计算排序分。
    int scorePlaceOrShiftMove(SearchContext& ctx, int32_t fromPos, int32_t toPos) const;

    // 为提子计算排序分。
    int scoreCaptureMove(SearchContext& ctx, int32_t pos) const;

    // ==================== 搜索执行 ====================

    // 在 ctx.board 上执行一个走法，并保存回退所需快照。
    void applyMove(SearchContext& ctx, const Move& move, Snapshot& snapshot);

    // 把 ctx.board 回退到快照记录的旧状态。
    void undoMove(SearchContext& ctx, const Snapshot& snapshot);

    // ==================== 置换表 ====================

    // 查询置换表；若命中精确值或命中后足以剪枝，则返回 true。
    // 命中时通过 ttMove 返回该节点已知的最佳走法（用于排序）。
    // hash 由调用方用 makeSearchHash() 计算一次后传入，
    // 避免 probe/store 各算一遍（canonical 模式下每遍要 16 次视角哈希）。
    // ply 用于胜负分的相对距离换算（见 storeTransposition）。
    bool probeTransposition(SearchContext& ctx, uint64_t hash, int depth, int& alpha, int& beta,
        int& value, Move& ttMove, int ply) const;

    // 从置换表槽位的 metaA 解包最佳走法（排序提示用；槽位无走法时保持 ttMove 原值）。
    static void unpackTTMove(uint32_t metaA, Move& ttMove);

    // 把当前节点结果写入置换表，同时记录该节点最佳走法。
    // 胜负分（|value| > WIN_SCORE - kMaxPly）在入库前换算成“距本节点的相对
    // 距离”（+ply），命中时再换算回绝对距离（-ply）：终端值 WIN_SCORE-ply
    // 编码的是距搜索根的绝对步数，不同 ply 命中同一局面时若不换算会读出
    // 错误的取胜/失败距离（恒偏乐观），影响引擎在多杀着线间的取舍。
    void storeTransposition(SearchContext& ctx, uint64_t hash, int depth, int value, int alpha, int beta,
        const Move& bestMove, int ply) const;

    // 当新的真实局面开始搜索时，切换到置换表的新 generation。
    void beginTranspositionGeneration();

    // ==================== 哈希 ====================

    // 全量重算编号规则的 hard 哈希增量累加器（局面被整体替换时调用）。
    void resetHardHashAccum(SearchContext& ctx) const;
    // 校验增量累加器与全量重算是否逐位一致（节流调用 / selfcheck 逐节点调用）。
    bool verifyHardHashAccum(SearchContext& ctx) const;

    // 按当前哈希模式返回本节点的置换表键。
    uint64_t makeSearchHash(SearchContext& ctx) const;

    // 普通（非规范化）局面哈希：编号规则 hard，普通规则 lite，
    // 并按需混入 selectedPos，与 canonical 视角的语义保持一致。
    uint64_t makePlainHash(SearchContext& ctx) const;

    // 直接对任意局面全量计算普通哈希（语义与 makePlainHash 逐位一致，
    // 但不依赖增量累加器）。供真实对局历史轨迹构建使用，频率低，全量重算没有开销问题。
    uint64_t plainHashOfBoard(const NineChess& board) const;

    // 回放真实对局命令历史，构建根局面之前的局面哈希轨迹（重复检测用）。
    void buildRealHistoryTrail(const NineChess& chess);

    // 对所有对称变换生成哈希，取最小值作为规范化 key。
    uint64_t makeCanonicalHash(SearchContext& ctx) const;

    // 在某一个具体对称视角下生成局面哈希。
    uint64_t makeSymmetryHash(SearchContext& ctx, const SymmetryVariant& symmetry) const;

    // 将 selectedPos 额外混入哈希，避免 ACTION_PLACE 状态丢失关键信息。
    uint64_t mixSelectedPos(uint64_t hash, int32_t selectedPos) const;

    // ==================== 评估 ====================

    // 按当前规则从 s_evalWeightsPerRule 取权重，并套用 SearchOptions 覆盖项。
    void refreshWeights();

    // 单遍扫描全部连线的双玩家三连统计：可提三连、活二、成三点与
    // “处于三连中的棋子掩码”一次算齐双方（统计域相同，合并后省去第二遍
    // 全量线扫描；evaluate 热路径专用）。
    // 成三点 = 该方活二唯一空位；多个活二落在不同成三点构成真双三连威胁。
    // 编号规则下，历史中已登记过的同编号三连不再计入可提三连，
    // 但其棋子仍处于三连中（不可被提），照常计入 inMillMask。
    struct MillScan {
        int claimable = 0;      // 可提三连（编号规则已剔除历史登记项）
        int openMills = 0;      // 活二（两子成线且第三点为空）
        int forkPoints = 0;     // 互不相同的成三点数
        uint32_t inMillMask = 0; // 处于己方三连中的棋子掩码
    };

    // collectExtras：是否顺带统计成三点/三连掩码（仅 forkThreat / millSafety
    // 非 0 时才需要；默认权重下这两项为 0，省掉每条线的两次位运算）。
    void countMillsBothSides(SearchContext& ctx, uint32_t occupied,
        MillScan& outP1, MillScan& outP2, bool collectExtras) const;

    // 判断某一方在指定三连线上形成的三连，是否已登记在历史中。
    bool isMillKeyInHistory(SearchContext& ctx, NineChess::Players player, uint32_t lineId) const;

    // 判断假设性落子后形成的新三连，其 MillKey 是否已在历史中。
    // 无法确定编号时保守返回 false（视为可提）。
    bool isHypotheticalMillInHistory(SearchContext& ctx, NineChess::Players player,
        uint32_t lineId, int32_t fromPos, int32_t toPos) const;

    // 开局落子时下一颗新棋子的编号。
    int32_t nextPlacementNumber(SearchContext& ctx, NineChess::Players player) const;

    // 统计某一方当前局面的机动性（occupied 由调用方传入，避免重复计算）。
    int countMobility(SearchContext& ctx, NineChess::Players player, uint32_t occupied) const;

    // 统计某点位穿过的己方线资源，用于估计此点的重要性。
    int countLinesThroughPos(SearchContext& ctx, NineChess::Players player, int32_t pos) const;

    // 估计把棋子占到 toPos 后可立即形成多少个可提三连。
    // 编号规则下，已在历史中登记过的同编号三连不计入。
    int countClaimableMillsAfterOccupy(SearchContext& ctx, NineChess::Players player,
        int32_t fromPos, int32_t toPos) const;

    // 统计某一方棋子所在点位的结构价值之和（board 为已套有效掩码的一方位棋盘）。
    int countPointValue(SearchContext& ctx, uint32_t board) const;

    // ==================== 工具 ====================

    // 判断两个走法在搜索语义上是否相同。
    bool isSameMove(const Move& lhs, const Move& rhs) const;

    // 把内部走法结构格式化成外部命令文本。
    std::string formatMove(const Move& move) const;

    // 每次搜索开始时按配置种子初始化随机源。
    void seedRng();

    // 重置类级统计计数。
    void resetStats();

    // 当前稳态时钟毫秒。
    static int64_t currentTimeMS();

    // 时间预算是否已耗尽（未设预算时恒为 false）。
    bool isTimeUp() const;

private:
    // 搜索开始时的根局面，不在递归中直接改动（多线程只读共享）。
    NineChess m_root;

    // 根局面之前的真实对局历史普通哈希（setChess 时回放命令历史构建，
    // 最多保留 kRepetitionMaxPly + 2 条；搜索开始时拷贝进各 SearchContext）。
    std::vector<uint64_t> m_realHistoryHashes;

    // 当前生效的评估权重（setChess/alphaBetaPruning 时按规则从表取值，
    // 再套用 SearchOptions 的覆盖项）。
    EvalWeights m_weights;

    // 预计算的全部对称变换表（多线程只读共享；AI 与开局库共用同一工具）。
    NineChessSymmetry m_symmetry;

    // 每个点位穿过的三连线数（= 结构价值），setChess 时按规则重建。
    std::array<int8_t, BOARD_SIZE> m_pointValue = {};

    // m_pointValue 的按字节预求和表（256 项，值为该字节各 set bit 对应点位价值之和）；
    // 点位价值只与 bit % 8 有关且最大为 3，故三个字节段可共用同一张表。
    std::array<uint8_t, 256> m_pointValueByteLut = {};

    // 外部请求停止搜索的原子标志（多线程共享）。
    std::atomic<bool> m_requiredQuit;

    // 主线程完成标志：工作线程在迭代边界检查，主线程结束后尽快退出。
    std::atomic<bool> m_masterDone;

    // 最近一次完整算完的迭代深度（对外发布值）。
    int m_lastCompletedDepth = 0;

    // 最近一次完整算完的迭代估值（对外发布值）。
    int m_lastCompletedValue = 0;

    // 全部迭代结束后对外公布的最佳走法。
    Move m_bestMove = {};

    // 最佳走法对应的命令行文本。
    std::string m_bestMoveText;

    // 最近一次搜索的耗时（毫秒）。
    int64_t m_lastSearchTimeMs = 0;

    // setChess 时记录的根局面已走命令数（randomPlies 闸门用；历史随后从副本剥离）。
    int32_t m_rootPlyCount = 0;

    // 当前 AI 实例正在使用的置换表 generation。
    uint32_t m_generation = 0;

    // 搜索配置。
    SearchOptions m_options;

    // 搜索统计（多线程汇总后的总量）。
    mutable SearchStats m_stats;

    // 时间预算截止时刻（稳态毫秒）；0 表示不限时。
    int64_t m_timeDeadline = 0;

    // 根节点随机选择的随机源。
    std::mt19937_64 m_rng;

    // 增量哈希校验开关与最近一次搜索的校验结果（selfcheck 用）。
    bool m_verifyHashAccum = false;
    bool m_hashVerifyFailed = false;

    // 对外发布的根走法分数（命令文本由 rootScoresText 生成）。
    std::vector<std::pair<Move, int>> m_rootScores;

    // 本实例私有的置换表，堆持有（16MB 不能内联进对象，否则栈上实例爆栈）。
    // 先手/后手各持一个 AI 实例，即天然按先后手分表互不共享；
    // 同一实例一次搜索内的全部 Lazy SMP 线程仍共用这一份（分片加锁并发安全）。
    std::unique_ptr<TTStore> m_tt = std::make_unique<TTStore>();

    // 按规则的评估权重表（定义见 ninechess_ai_ab.cpp，四行初始值相同）。
    static const EvalWeights s_evalWeightsPerRule[RULE_COUNT];

    // benchmark 搜索探针（仅 searchregression.cpp 定义该宏时参与编译）：
    // 白盒访问静默搜索/置换表内部，用于语义回归；常规构建完全不受影响。
#ifdef NINECHESS_AI_AB_PROBE_FRIEND
    friend class NineChessAiAbProbeAccess;
#endif
};
