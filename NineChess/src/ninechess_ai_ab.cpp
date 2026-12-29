/****************************************************************************
** NineChess - Alpha-Beta AI
** 以Alpha-Beta算法设计的AI下棋程序，实现等价局面和置换表功能 ***************/

#include "ninechess_ai_ab.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

// 按规则的评估权重表。调参按行独立修改；各列含义见 EvalWeights 字段注释。
// 2026-09-15 起（提交 42980e5）按规则差异化定稿，2026-10 冲刺2 维持该表不变：
// 曾试"待提=在盘同价"（capture 160/180-220 → 128/128，2026-10 冲刺1 A2），
// 但该改动的 A/B（EvalAbRow variant 8，仅规则2、20 局）验证时混入了后来实证
// 净负的 MDP（见 sprint2 报告），"中性"结论不可靠；按经验最稳原则回退为
// 2026-09 表。capture 语义修正列为后续单变量实验项（须按新对战规范重测）。
//           开局: 盘子  手牌  三连 活二 | 中局: 子 三连 活二 机动 | 提子: 开局 中局 | 双三 闷杀 安全
const NineChess_AI_AB::EvalWeights NineChess_AI_AB::s_evalWeightsPerRule[RULE_COUNT] = {
    /* 0 成三棋 */ { 128,  160,  180,  64,      128, 180,  64,  10,       160,  180,    180,  400,   0 },
    /* 1 打三棋 */ { 128,  160,  180,  64,      128, 180,  64,  10,       160,  180,    180,  400,   0 },
    /* 2 九连棋 */ { 128,  160,    0,  64,      180,   0,  64,  10,       160,  220,      0,    0,   0 },
    /* 3 莫里斯 */ { 128,  160,  180,  64,      128, 180,  64,  24,       160,  180,    180,  400,   0 },
};

namespace {

// ===== 哈希雪崩：进 TT 前把稠密位展开的键打散 =====
inline uint64_t mix64(uint64_t value)
{
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

inline int clampScore(int value, int lower, int upper)
{
    return value < lower ? lower : (value > upper ? upper : value);
}

} // namespace

NineChess_AI_AB::NineChess_AI_AB()
    : m_requiredQuit(false),
      m_masterDone(false)
{
    m_bestMoveText = "error!";
    m_pointValue.fill(0);
}

uint32_t NineChess_AI_AB::defaultThreadCount()
{
    // 依据本机逻辑核心数给一个“开箱即用”的默认线程数：
    // 实测 Lazy SMP 扩展性为 4 线程约 3.7 倍 NPS、8 线程约 6.3 倍、16 线程约 8.8 倍，
    // 16 线程以上收益已明显递减，且桌面对局需要给界面/系统保留核心，故封顶 16。
    const unsigned hardware = std::thread::hardware_concurrency();
    if (hardware == 0u) {
        // 查询失败（部分平台/沙箱环境返回 0）时的保守猜测。
        return 4u;
    }
    if (hardware <= 2u) {
        return 1u;
    }
    if (hardware <= 4u) {
        return hardware - 1u;
    }
    return static_cast<uint32_t>(std::min<unsigned>(hardware - 2u, 16u));
}

void NineChess_AI_AB::refreshWeights()
{
    if (m_options.useCustomWeights) {
        // 调参/实验模式：整行覆盖（winPressure 仍是选项，不在表内）。
        m_weights = m_options.weights;
        return;
    }
    m_weights = s_evalWeightsPerRule[m_root.getRuleIndex()];
    if (m_options.stalematePressureWeight >= 0) {
        m_weights.stalematePressure = m_options.stalematePressureWeight;
    }
    if (m_options.forkThreatWeight >= 0) {
        m_weights.forkThreat = m_options.forkThreatWeight;
    }
    if (m_options.millSafetyWeight >= 0) {
        m_weights.millSafety = m_options.millSafetyWeight;
    }
}

void NineChess_AI_AB::setChess(const NineChess& chess)
{
    m_root = chess;
    // 根随机 randomPlies 需要"当前已走手数"：命令历史即将从副本剥离（见下），
    // 先在这里记录口径（摆/走/提各计 1，与限步判和同口径）。
    m_rootPlyCount = static_cast<int32_t>(chess.getCmdList()->size());
    refreshWeights();
    m_requiredQuit.store(false);
    m_masterDone.store(false);
    m_lastCompletedDepth = 0;
    m_lastCompletedValue = 0;
    m_bestMove = Move();
    m_bestMoveText = "error!";
    beginTranspositionGeneration();
    m_symmetry.build(chess);
    for (int32_t pos = 0; pos < BOARD_SIZE; ++pos) {
        m_pointValue[pos] = static_cast<int8_t>(chess.m_posLineCount[pos]);
    }
    // 顺带填充按字节预求和的点位价值表（m_pointValue 最大为 3，单字节总和不超过 24）。
    for (uint32_t byteVal = 0; byteVal < 256; ++byteVal) {
        uint32_t sum = 0;
        for (int bit = 0; bit < 8; ++bit) {
            if (byteVal & (1u << bit)) {
                sum += static_cast<uint32_t>(m_pointValue[bit]);
            }
        }
        m_pointValueByteLut[byteVal] = static_cast<uint8_t>(sum);
    }
    // 回放真实对局历史，构建重复检测用的局面哈希轨迹。
    buildRealHistoryTrail(chess);

    // 搜索工作副本瘦身：命令历史与搜索无关，但每次迭代 ctx.board = m_root
    // 都会深拷贝这份 vector<string>（对局越长越贵，300 步的棋每迭代
    // 每线程拷贝上百个 string）。轨迹已在上面从原始局面构建完毕，
    // 这里把副本内的历史清掉。调用方传入的原局面不受影响。
    m_root.m_cmdHistory.clear();
    m_root.m_cmdHistory.shrink_to_fit();
}

void NineChess_AI_AB::buildRealHistoryTrail(const NineChess& chess)
{
    m_realHistoryHashes.clear();
    const std::vector<std::string>& history = chess.getCmdHistory();
    if (history.empty()) {
        return;
    }

    // 在一副临时棋上回放命令历史，逐命令记录局面普通哈希。
    // 命令历史只含走子/提子/终局命令（与保存的棋谱同一格式），
    // 终局命令（认输/判和）之后不会再有 AI 搜索，遇到执行失败即停止回放。
    // 变换命令会改写历史文本，因此回放结果与变换后的根局面保持一致。
    NineChess replay;
    replay.setRule(chess.getRuleIndex());
    replay.start();
    const size_t keep = static_cast<size_t>(kRepetitionMaxPly) + 2;
    for (const std::string& cmd : history) {
        if (!replay.command(cmd.c_str())) {
            break;
        }
        m_realHistoryHashes.push_back(plainHashOfBoard(replay));
    }
    if (m_realHistoryHashes.size() > keep) {
        m_realHistoryHashes.erase(m_realHistoryHashes.begin(),
            m_realHistoryHashes.end() - static_cast<std::ptrdiff_t>(keep));
    }
}

uint64_t NineChess_AI_AB::plainHashOfBoard(const NineChess& board) const
{
    // 与 makePlainHash() 逐位一致的全量重算版本：
    // 编号规则用 getHashHard()（内部与 hardHashCombine(lite, 全量层累加, 全量历史累加) 等价），
    // 普通规则用 getHashLite()，再按同样的规则混入 selectedPos。
    uint64_t hash = board.m_rule.allowRepeatedMills
        ? board.m_data.getHashLite()
        : board.m_data.getHashHard();

    int32_t selectedPos = -1;
    if (board.getPhase() == GAME_MID
        && board.getAction() == ACTION_PLACE
        && board.isValidPos(board.m_selectedPos)) {
        selectedPos = board.m_selectedPos;
    }
    return mixSelectedPos(hash, selectedPos);
}

void NineChess_AI_AB::clearTranspositionTable()
{
    TTStore& store = *m_tt;
    {
        std::lock_guard<std::mutex> lock(store.metaMutex);
        store.generation = 0u;
    }
    for (TTStore::Shard& shard : store.shards) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (TTStore::TTBucket& bucket : shard.buckets) {
            for (TTStore::TTSlot& slot : bucket.slotArray) {
                slot = TTStore::TTSlot();
            }
        }
    }
}

void NineChess_AI_AB::snapshotStats(SearchStats& out) const
{
    out.nodes.store(m_stats.nodes.load());
    out.ttProbes.store(m_stats.ttProbes.load());
    out.ttHits.store(m_stats.ttHits.load());
    out.ttStores.store(m_stats.ttStores.load());
    out.betaCutoffs.store(m_stats.betaCutoffs.load());
    out.repetitionHits.store(m_stats.repetitionHits.load());
}

std::string NineChess_AI_AB::rootScoresText() const
{
    std::string out;
    for (const auto& item : m_rootScores) {
        out += formatMove(item.first);
        out += " = ";
        out += std::to_string(item.second);
        out += "\n";
    }
    return out;
}

int64_t NineChess_AI_AB::currentTimeMS()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool NineChess_AI_AB::isTimeUp() const
{
    return m_timeDeadline > 0 && currentTimeMS() >= m_timeDeadline;
}

void NineChess_AI_AB::resetStats()
{
    m_stats.nodes.store(0u);
    m_stats.ttProbes.store(0u);
    m_stats.ttHits.store(0u);
    m_stats.ttStores.store(0u);
    m_stats.betaCutoffs.store(0u);
    m_stats.repetitionHits.store(0u);
}

void NineChess_AI_AB::seedRng()
{
    uint64_t seed = m_options.seed != 0u
        ? m_options.seed
        : static_cast<uint64_t>(std::random_device{}());
    // 固定种子时也按手数换流：随机层的抽签在每次搜索改从新的流位置开始。
    // 只影响"精确同分候选集内的抽签成员"（各候选分差为 0，交换不影响强度），
    // 但能保证复现局面（重复循环、对称等价重逢）不会每手抽到同一个成员——
    // 否则"等价局面不重复落子"的目标在种子驱动的对局里失效。
    seed = mix64(seed ^ (0x9E3779B97F4A7C15ULL
        * static_cast<uint64_t>(m_rootPlyCount + 1)));
    m_rng.seed(seed);
}

int NineChess_AI_AB::alphaBetaPruning(int depth)
{
    // 采用迭代加深：
    // 1. 浅层结果可以为深层排序；
    // 2. 如果外部要求中断或时间预算耗尽，仍然能保留“最后一次完整算完”的 best move。
    const int64_t startTime = currentTimeMS();
    m_lastCompletedDepth = 0;
    m_lastCompletedValue = 0;
    resetStats();
    m_hashVerifyFailed = false;
    refreshWeights();
    m_rootScores.clear();
    m_timeDeadline = m_options.timeLimitMs > 0
        ? startTime + m_options.timeLimitMs : 0;
    if (depth > kMaxPly - 1) {
        depth = kMaxPly - 1;
    }
    if (depth < 0) {
        depth = 0;
    }
    // 动态深度：开局（摆子阶段）分支数约为中局的三倍，等深度下节点数差百倍量级，
    // 同样的深度上限会让中局搜索“瞬间结束”而开局“耗尽预算”。
    // 中局根局面追加 2 层，把固定深度模式下的时间预算向中局倾斜。
    // 限时模式（timeLimitMs > 0）下同样生效：搜索到请求深度即止，
    // 时间预算只作为超时中断的上限，不再用来放开深度上限。
    // （2026-09-13 回退“限时放开深度到 kMaxPly-1”的旧行为。）
    if (m_options.dynamicDepth && m_root.getPhase() == GAME_MID) {
        depth = std::min(depth + 2, kMaxPly - 1);
    }
    m_masterDone.store(false);
    seedRng();

    const uint32_t threadCount = std::max(1u, m_options.threads);

    if (threadCount == 1) {
        SearchContext ctx;
        ctx.board = m_root;
        runIterativeDeepening(ctx, depth, true);
        if (m_options.randomness > 0 && ctx.lastCompletedDepth >= 1) {
            applyExactRootScoring(ctx);
        }
        publishResults(ctx, startTime);
        aggregateStats(&ctx, 1);
        return m_lastCompletedValue;
    }

    // Lazy SMP：N 个线程各自独立跑同一套迭代加深，共享本实例的分片置换表；
    // 工作线程的搜索结果通过置换表反馈给主线程的后续迭代。
    std::vector<SearchContext> contexts(threadCount);
    std::vector<std::thread> workers;
    workers.reserve(threadCount - 1);
    for (uint32_t i = 1; i < threadCount; ++i) {
        contexts[i].board = m_root;
        workers.emplace_back(&NineChess_AI_AB::runWorkerSearch, this, &contexts[i], depth);
    }
    contexts[0].board = m_root;
    runIterativeDeepening(contexts[0], depth, true);
    m_masterDone.store(true);
    for (std::thread& worker : workers) {
        worker.join();
    }
    // Lazy SMP 迭代加深阶段结束，复位主线程完成标志：随后的根随机精确打分
    // （applyExactRootScoring）是正式打分搜索，绝不能被 smpPromptStop 误中止。
    m_masterDone.store(false);

    // 采用完成深度最大的上下文（平局取主线程）。
    size_t bestIndex = 0;
    for (size_t i = 1; i < contexts.size(); ++i) {
        if (contexts[i].lastCompletedDepth > contexts[bestIndex].lastCompletedDepth) {
            bestIndex = i;
        }
    }
    SearchContext& chosen = contexts[bestIndex];
    if (m_options.randomness > 0 && chosen.lastCompletedDepth >= 1) {
        applyExactRootScoring(chosen);
    }
    publishResults(chosen, startTime);
    aggregateStats(contexts.data(), contexts.size());
    return m_lastCompletedValue;
}

void NineChess_AI_AB::runIterativeDeepening(SearchContext& ctx, int depth, bool isMaster)
{
    ctx.lastCompletedDepth = 0;
    // 局面刚被整体设置为根局面，增量哈希累加器需全量重建。
    resetHardHashAccum(ctx);
    ctx.lastCompletedValue = evaluate(ctx, 0);
    ctx.bestMove = Move();
    ctx.bestMoveText = "error!";

    MoveList rootMoves;
    generateMoves(ctx, rootMoves);
    if (rootMoves.count == 0) {
        return;
    }

    orderMoves(ctx, rootMoves, true, Move(), 0);
    ctx.bestMove = rootMoves.moves[0];
    ctx.bestMoveText = formatMove(ctx.bestMove);

    if (depth <= 0) {
        return;
    }

    for (int currentDepth = 1; currentDepth <= depth; ++currentDepth) {
        if (m_requiredQuit.load() || isTimeUp()) {
            break;
        }
        if (!isMaster && m_masterDone.load()) {
            break;
        }

        ctx.board = m_root;
        resetHardHashAccum(ctx);
        ctx.iterationAborted = false;

        // 重复检测播种：positionHistory[0] 记为根局面哈希，
        // 这样搜索走法循环转回根局面时，常规的 back=2/4/6/8 比较就能捕获；
        // 同时携带根局面之前的真实对局历史轨迹。
        ctx.positionHistory[0] = makePlainHash(ctx);
        ctx.realTrailCount = static_cast<int>(m_realHistoryHashes.size());
        for (size_t i = 0; i < m_realHistoryHashes.size()
            && i < ctx.realTrail.size(); ++i) {
            ctx.realTrail[i] = m_realHistoryHashes[i];
        }

        int value = 0;
        if (m_options.aspirationWindows && currentDepth >= 3
            && ctx.lastCompletedValue > -WIN_SCORE + 100
            && ctx.lastCompletedValue < WIN_SCORE - 100) {
            // Aspiration：以上一迭代估值为中心收窄根窗口，减少不必要的子树展开。
            // 本游戏估值跨层跳变大（一个三连 112、一次提子 220），
            // 因此采用渐进放宽：先窄窗口，失败后窗口 ×3，仍失败才全窗口重搜。
            const int baseDelta = 300;
            int delta = baseDelta;
            int narrowAlpha = ctx.lastCompletedValue - delta;
            int narrowBeta = ctx.lastCompletedValue + delta;
            value = searchRoot(ctx, currentDepth, narrowAlpha, narrowBeta);
            if (ctx.iterationAborted) {
                break;
            }
            if (value <= narrowAlpha || value >= narrowBeta) {
                ctx.board = m_root;
                resetHardHashAccum(ctx);
                ctx.iterationAborted = false;
                delta *= 3;
                narrowAlpha = ctx.lastCompletedValue - delta;
                narrowBeta = ctx.lastCompletedValue + delta;
                value = searchRoot(ctx, currentDepth, narrowAlpha, narrowBeta);
                if (ctx.iterationAborted) {
                    break;
                }
                if (value <= narrowAlpha || value >= narrowBeta) {
                    ctx.board = m_root;
                    resetHardHashAccum(ctx);
                    ctx.iterationAborted = false;
                    value = searchRoot(ctx, currentDepth, -INF_SCORE, INF_SCORE);
                    if (ctx.iterationAborted) {
                        break;
                    }
                }
            }
        }
        else {
            value = searchRoot(ctx, currentDepth, -INF_SCORE, INF_SCORE);
            if (ctx.iterationAborted) {
                break;
            }
        }

        ctx.lastCompletedDepth = currentDepth;
        ctx.lastCompletedValue = value;
        ctx.bestMove = ctx.iterationBestMove;
        ctx.bestMoveText = formatMove(ctx.bestMove);
        ctx.rootScores = ctx.iterationRootScores;
    }
}

void NineChess_AI_AB::runWorkerSearch(SearchContext* ctx, int depth)
{
    runIterativeDeepening(*ctx, depth, false);
}

void NineChess_AI_AB::publishResults(SearchContext& ctx, int64_t startTime)
{
    m_lastCompletedDepth = ctx.lastCompletedDepth;
    m_lastCompletedValue = ctx.lastCompletedValue;
    m_bestMove = ctx.bestMove;
    m_bestMoveText = ctx.bestMoveText;
    m_rootScores = ctx.rootScores;
    m_lastSearchTimeMs = currentTimeMS() - startTime;
}

void NineChess_AI_AB::aggregateStats(const SearchContext* contexts, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        m_stats.nodes.fetch_add(contexts[i].stats.nodes);
        m_stats.ttProbes.fetch_add(contexts[i].stats.ttProbes);
        m_stats.ttHits.fetch_add(contexts[i].stats.ttHits);
        m_stats.ttStores.fetch_add(contexts[i].stats.ttStores);
        m_stats.betaCutoffs.fetch_add(contexts[i].stats.betaCutoffs);
        m_stats.repetitionHits.fetch_add(contexts[i].stats.repetitionHits);
    }
}

void NineChess_AI_AB::applyExactRootScoring(SearchContext& ctx)
{
    // 根节点随机选择的"精确打分"阶段（2026-10 重构为两层策略 + 等价类分组）：
    // 1. 开局层（根局面命令数 < randomPlies）：候选窗口 = 根方视角分差 ≤ gap，
    //    组间 softmax 加权随机——开局对称等价着法多、随机损失小，是多样性的主力；
    // 2. 全程层（之后每个根局面）：候选窗口收窄为 gap=0，即**精确同分**的走法
    //    均匀随机，零强度损失，却保证引擎不会在等价局面上永远落子在同一处；
    // 3. 等价类分组：根走法按"走后局面的 canonical hash"归类，同组即 16 视角
    //    等价。每组只搜一个代表、把分数赋给全组，组内均匀抽签——随机性包含
    //    等价局面是**可证明**的（不再依赖"分数恰好相等"），同时省掉等价着法的
    //    重复全深搜索；组间仍按 gap/softmax 选择（得分接近的其它出招）。
    // 4. 评估值是 P1 视角，根方可能是最小化方（后手），窗口方向与比较符按根方
    //    视角换算（2026-09-14 修正；此前按 P1 固定视角写死会让后手根主动选劣招）。
    const int depth = ctx.lastCompletedDepth;
    if (depth < 1) {
        return;
    }
    // 进入根随机精确打分前确保 m_masterDone 为 false：此处会并行调用 search 打分组代表，
    // 若残留 Lazy SMP 的 masterDone=true，smpPromptStop 会把组打分当成无用尾活提前中止，
    // 导致候选组被大量丢弃、抽签候选集失真。
    m_masterDone.store(false);
    const bool openingPhase = m_options.randomPlies <= 0
        || m_rootPlyCount < m_options.randomPlies;
    if (!openingPhase && !m_options.randomTieLayer) {
        return; // 旧行为：randomPlies 之后完全恢复纯最优。
    }
    // 开局层用配置 gap（≥1）；全程层用 randomGapMid（默认 0 = 仅精确同分）。
    const int gap = openingPhase
        ? std::max(1, m_options.randomGap)
        : std::max(0, m_options.randomGapMid);
    const bool rootMaximizing = ctx.board.getTurn() == PLAYER1;
    // 根方视角值：根方在自己的视角下最大化（后手 = -P1 视角）。
    const auto toRootPov = [rootMaximizing](int value) {
        return rootMaximizing ? value : -value;
    };

    ctx.board = m_root;
    resetHardHashAccum(ctx);
    MoveList moves;
    generateMoves(ctx, moves);
    if (moves.count <= 1) {
        return;
    }

    orderMoves(ctx, moves, true, Move(), 0,
        m_options.rootPvOrdering ? &ctx.rootScores : nullptr);

    // ---- 等价类分组（2026-10）：走后局面的 canonical hash 相同即为 16 视角等价 ----
    // 等价走法走出的局面在转置表语义下是同一条目，评估与搜索树同构；因此每组
    // 只需搜一个代表，把分数赋给全组。这既把"等价局面随机"从"分数恰好相等"
    // 变成可证明的保证，也省掉对称等价着法的重复全深搜索（空盘 24 个落点从
    // 24 次搜索降为 1 次）。
    struct RootGroup {
        uint64_t cls = 0;
        std::vector<Move> members;
        int value = 0;
        bool scored = false;
    };
    std::vector<RootGroup> groups;
    groups.reserve(moves.count);
    for (size_t i = 0; i < moves.count; ++i) {
        Snapshot snapshot;
        ctx.board = m_root;
        resetHardHashAccum(ctx);
        applyMove(ctx, moves.moves[i], snapshot);
        const uint64_t cls = makeCanonicalHash(ctx);
        undoMove(ctx, snapshot);

        bool merged = false;
        for (RootGroup& group : groups) {
            if (group.cls == cls) {
                group.members.push_back(moves.moves[i]);
                merged = true;
                break;
            }
        }
        if (!merged) {
            RootGroup group;
            group.cls = cls;
            group.members.push_back(moves.moves[i]);
            groups.push_back(group);
        }
    }

    // 定位迭代最优走法所在的组（先搜它，作为其余组的分差基准）。
    int bestGroup = -1;
    for (size_t i = 0; i < groups.size() && bestGroup < 0; ++i) {
        for (const Move& member : groups[i].members) {
            if (isSameMove(member, ctx.bestMove)) {
                bestGroup = static_cast<int>(i);
                break;
            }
        }
    }
    if (bestGroup < 0) {
        return; // 理论上不会发生（bestMove 来自同一根局面的走法生成）
    }

    // 重新推导最优走法的精确值作为分差基准：Lazy SMP 的工作线程会在搜索期间回填
    // 更深层的 TT 条目，迭代值与之相比可能偏浅（实测直接沿用 lastCompletedValue
    // 会让后续组的窗口偏低、节点 +30%）。这一次重推是必要的。
    // 2026-10 试过以迭代值为中心的小窗口重推（±1 → ±64 → 全窗）：空盘这类
    // "大量走法同值"的局面里，窄窗要证明精确值就必须把等值子树全部算清，
    // 实测 813ms → 1065ms，反而更贵；已回退为全窗重推。
    int bestValue = 0;
    {
        Snapshot snapshot;
        ctx.board = m_root;
        resetHardHashAccum(ctx);
        applyMove(ctx, ctx.bestMove, snapshot);
        bestValue = search(ctx, depth - 1, -INF_SCORE, INF_SCORE, 1);
        undoMove(ctx, snapshot);
        if (ctx.iterationAborted) {
            return;
        }
    }
    groups[static_cast<size_t>(bestGroup)].value = bestValue;
    groups[static_cast<size_t>(bestGroup)].scored = true;

    // 其余组：每组只搜一个代表。候选窗口 = 根方视角分差 ≤ gap 的闭区间，
    // 边界各放开 1 分让分差恰为 gap 的走法取得精确值并通过比较符：
    // 先手根（最大化）：窗口 [best-gap-1, +INF]，保留 value > best-gap-1；
    // 后手根（最小化）：窗口 [-INF, best+gap+1]，保留 value < best+gap+1。
    std::vector<size_t> taskGroups;
    taskGroups.reserve(groups.size());
    for (size_t i = 0; i < groups.size(); ++i) {
        if (static_cast<int>(i) != bestGroup) {
            taskGroups.push_back(i);
        }
    }

    // 单组代表走法的走法应用 / 窗口搜索 / 回退（串行与并行共用）。
    // 调用方负责在进入前把 sc.board 置为 m_root 并重置硬哈希累加器。
    const auto scoreGroup = [&](SearchContext& sc, size_t gi, int& valueOut) -> bool {
        Snapshot snapshot;
        applyMove(sc, groups[gi].members.front(), snapshot);
        int value = 0;
        bool withinGap = false;
        if (rootMaximizing) {
            const int alpha = std::max(-INF_SCORE, bestValue - gap - 1);
            value = search(sc, depth - 1, alpha, INF_SCORE, 1);
            withinGap = value > alpha;
        }
        else {
            const int beta = std::min(INF_SCORE, bestValue + gap + 1);
            value = search(sc, depth - 1, -INF_SCORE, beta, 1);
            withinGap = value < beta;
        }
        undoMove(sc, snapshot);
        valueOut = value;
        return withinGap;
    };

    const bool runParallel = m_options.parallelRootScoring && m_options.threads > 1
        && taskGroups.size() > 1;
    if (!runParallel) {
        for (size_t k = 0; k < taskGroups.size(); ++k) {
            if (m_requiredQuit.load() || isTimeUp()) {
                break; // 时间到：候选集按已搜到的部分生效（最优组恒在候选内）
            }
            const size_t gi = taskGroups[k];
            ctx.board = m_root;
            resetHardHashAccum(ctx);
            int value = 0;
            const bool withinGap = scoreGroup(ctx, gi, value);

            if (ctx.iterationAborted) {
                break;
            }
            if (withinGap) {
                groups[gi].value = value;
                groups[gi].scored = true;
            }
        }
    }
    else {
        // 并行路径（2026-10）：每个工作线程复用一个独立 SearchContext（TT 仍共享、分片加锁），
        // 只并行"组代表搜索"；最优组重推必须先行（各组窗口以它的精确值为基准）。
        std::atomic<size_t> nextTask{0u};
        const size_t workerCount = std::min<size_t>(m_options.threads, taskGroups.size());
        std::vector<LocalStats> workerStats(workerCount);
        const auto worker = [&](size_t workerId) {
            SearchContext local;
            for (;;) {
                const size_t k = nextTask.fetch_add(1u, std::memory_order_relaxed);
                if (k >= taskGroups.size()) {
                    break;
                }
                if (m_requiredQuit.load() || isTimeUp()) {
                    break;
                }
                const size_t gi = taskGroups[k];

                // 复用 local 时把搜索输入状态重置为与旧版"全新 local"完全一致，
                // 保证各组分数不随任务调度顺序或复用历史变化。
                local.killers = {};
                local.history = {};
                local.iterationAborted = false;
                local.nodeCounterForTime = 0;
                local.hashVerifyCounter = 0;
                local.hashVerifyFailed = false;
                local.board = m_root;
                resetHardHashAccum(local);
                // 与单线程路径同口径的重复检测种子：根局面哈希 + 真实的根前轨迹。
                local.realTrailCount = static_cast<int>(m_realHistoryHashes.size());
                for (size_t t = 0; t < m_realHistoryHashes.size()
                    && t < local.realTrail.size(); ++t) {
                    local.realTrail[t] = m_realHistoryHashes[t];
                }
                local.positionHistory[0] = makePlainHash(local);

                int value = 0;
                const bool withinGap = scoreGroup(local, gi, value);

                if (!local.iterationAborted && withinGap) {
                    groups[gi].value = value;
                    groups[gi].scored = true;
                }
            }
            // local.stats 跨任务累加，每个 worker 只写自己的槽位（无数据竞争）。
            workerStats[workerId] = local.stats;
        };

        std::vector<std::thread> pool;
        pool.reserve(workerCount > 0 ? workerCount - 1 : 0);
        for (size_t t = 1; t < workerCount; ++t) {
            pool.emplace_back(worker, t);
        }
        worker(0);
        for (std::thread& thread : pool) {
            thread.join();
        }
        // 所有 worker 退出后再由单线程汇总统计。
        for (size_t w = 0; w < workerCount; ++w) {
            ctx.stats.nodes += workerStats[w].nodes;
            ctx.stats.ttProbes += workerStats[w].ttProbes;
            ctx.stats.ttHits += workerStats[w].ttHits;
            ctx.stats.ttStores += workerStats[w].ttStores;
            ctx.stats.betaCutoffs += workerStats[w].betaCutoffs;
            ctx.stats.repetitionHits += workerStats[w].repetitionHits;
        }
    }

    // 候选组按根方视角降序（同分按 canonical key 稳定排序）。
    std::vector<size_t> candidates;
    candidates.reserve(groups.size());
    for (size_t i = 0; i < groups.size(); ++i) {
        if (groups[i].scored) {
            candidates.push_back(i);
        }
    }
    std::sort(candidates.begin(), candidates.end(), [&](size_t lhs, size_t rhs) {
        const int lv = toRootPov(groups[lhs].value);
        const int rv = toRootPov(groups[rhs].value);
        if (lv != rv) {
            return lv > rv;
        }
        return groups[lhs].cls < groups[rhs].cls;
    });

    // 诊断输出：按组展开全部成员，等价走法显示同分。
    std::vector<std::pair<Move, int>> exact;
    exact.reserve(moves.count);
    size_t totalMembers = 0;
    for (size_t index : candidates) {
        for (const Move& member : groups[index].members) {
            exact.push_back(std::make_pair(member, groups[index].value));
        }
        totalMembers += groups[index].members.size();
    }
    ctx.rootScores = exact;

    if (m_options.randomness == 0 || totalMembers <= 1) {
        return;
    }

    // 组间选择：gap>0（开局层/显式近似分）或显式允许跨类同分抽签时按 softmax 抽组；
    // 否则（全程层默认）只在最优组内随机——有限深度下"分数恰好相等"不等于等价，
    // 跨类抽签会把结构不同的最优走法混在一起（规则1 实测 −9）；组内成员互为 16 视角
    // 等价，随机无强度损失。
    size_t chosenGroup = candidates.front();
    if (gap > 0 || m_options.randomTieAcrossGroups) {
        const double temperature = std::max(1.0, static_cast<double>(gap) / 3.0);
        const double bestScore =
            static_cast<double>(toRootPov(groups[candidates.front()].value));
        std::vector<double> weights;
        weights.reserve(candidates.size());
        double total = 0.0;
        for (size_t index : candidates) {
            const double w = std::exp(
                (static_cast<double>(toRootPov(groups[index].value)) - bestScore) / temperature);
            weights.push_back(w);
            total += w;
        }

        std::uniform_real_distribution<double> dist(0.0, total);
        const double draw = dist(m_rng);
        double acc = 0.0;
        for (size_t i = 0; i < candidates.size(); ++i) {
            acc += weights[i];
            if (draw <= acc) {
                chosenGroup = candidates[i];
                break;
            }
        }
    }

    const std::vector<Move>& members = groups[chosenGroup].members;
    size_t pick = 0;
    if (members.size() > 1) {
        std::uniform_int_distribution<size_t> memberDist(0, members.size() - 1);
        pick = memberDist(m_rng);
    }
    ctx.bestMove = members[pick];
    ctx.bestMoveText = formatMove(ctx.bestMove);
}

const char* NineChess_AI_AB::bestMove()
{
    return m_bestMoveText.empty() ? "error!" : m_bestMoveText.c_str();
}

int NineChess_AI_AB::searchRoot(SearchContext& ctx, int depth, int alpha, int beta)
{
    // 根节点与普通节点的区别在于：
    // 普通节点只关心分值，根节点还需要把“哪一步走到这个分值”记下来。
    MoveList moves;
    generateMoves(ctx, moves);
    if (moves.count == 0) {
        return evaluate(ctx, 0);
    }

    ctx.iterationRootScores.clear();
    // 用上一迭代的根走法分数做 PV 排序（首次迭代时为空，退回纯静态序）。
    orderMoves(ctx, moves, true, Move(), 0,
        m_options.rootPvOrdering ? &ctx.rootScores : nullptr);

    const bool maximizing = ctx.board.getTurn() == PLAYER1;
    int bestValue = maximizing ? -INF_SCORE : INF_SCORE;
    ctx.iterationBestMove = moves.moves[0];

    for (size_t i = 0; i < moves.count; ++i) {
        if (m_requiredQuit.load() || isTimeUp()
            || (m_options.smpPromptStop && m_masterDone.load())) {
            ctx.iterationAborted = true;
            break;
        }
        ++ctx.stats.nodes;

        Snapshot snapshot;
        applyMove(ctx, moves.moves[i], snapshot);
        int value = 0;
        if (m_options.pvsFix && m_options.pvSearch && i > 0u) {
            // 根节点 PVS（pvsFix）：非首走法先零宽窗口试探，仅当值落回
            // (alpha, beta) 内才以当前全窗重搜。maximizer 试探 [alpha, alpha+1]，
            // minimizer 试探 [beta-1, beta]（循环不变量保证 alpha < beta，窗口有效）。
            value = maximizing
                ? search(ctx, depth - 1, alpha, alpha + 1, 1)
                : search(ctx, depth - 1, beta - 1, beta, 1);
            undoMove(ctx, snapshot);
            if (ctx.iterationAborted) {
                break;
            }
            if (value > alpha && value < beta) {
                applyMove(ctx, moves.moves[i], snapshot);
                value = search(ctx, depth - 1, alpha, beta, 1);
                undoMove(ctx, snapshot);
            }
        }
        else {
            value = search(ctx, depth - 1, alpha, beta, 1);
            undoMove(ctx, snapshot);
        }

        if (ctx.iterationAborted) {
            break;
        }

        ctx.iterationRootScores.push_back(std::make_pair(moves.moves[i], value));

        if (maximizing) {
            if (value > bestValue || (value == bestValue && i == 0u)) {
                bestValue = value;
                ctx.iterationBestMove = moves.moves[i];
            }
            if (bestValue > alpha) {
                alpha = bestValue;
            }
        }
        else {
            if (value < bestValue || (value == bestValue && i == 0u)) {
                bestValue = value;
                ctx.iterationBestMove = moves.moves[i];
            }
            if (bestValue < beta) {
                beta = bestValue;
            }
        }

        if (alpha >= beta) {
            break;
        }
    }

    return bestValue;
}

int NineChess_AI_AB::search(SearchContext& ctx, int depth, int alpha, int beta, int ply)
{
    if (m_requiredQuit.load()) {
        ctx.iterationAborted = true;
        return evaluate(ctx, ply);
    }

    // 时间预算：每 1024 个节点检查一次，避免高频时钟调用拖慢搜索。
    // smpPromptStop 开启时 worker 同步检查 m_masterDone（主线程恒在完成后才置位，不影响主线程自身）。
    if ((++ctx.nodeCounterForTime & 1023u) == 0u
        && (isTimeUp() || (m_options.smpPromptStop && m_masterDone.load()))) {
        ctx.iterationAborted = true;
        return evaluate(ctx, ply);
    }
    ++ctx.stats.nodes;

    if (ctx.board.getPhase() == GAME_OVER) {
        return evaluateTerminal(ctx, ply);
    }

    // 普通哈希缓存：浅层重复检测算过就直接复用为 TT key（plain 模式），
    // 避免前 kRepetitionMaxPly 层中局/Plain 模式下每节点算两遍普通哈希。
    uint64_t plainHashCache = 0;
    bool hasPlainHashCache = false;

    // 重复检测：2/4/6/8 层内回到完全相同局面时，给当前轮次一个小惩罚，
    // 让引擎主动避免无意义的互磨循环。只在前 kRepetitionMaxPly 层进行
    // （深层节点数量巨大，逐个计算普通哈希会拖慢搜索，而重复主要影响浅层计划）。
    if (m_options.repetitionPenalty > 0 && ply <= kRepetitionMaxPly) {
        plainHashCache = makePlainHash(ctx);
        hasPlainHashCache = true;
        ctx.positionHistory[ply] = plainHashCache;
        bool repeated = false;
        for (int back = 2; back <= 8 && back <= ply; back += 2) {
            if (ctx.positionHistory[ply - back] == ctx.positionHistory[ply]) {
                repeated = true;
                break;
            }
        }
        if (!repeated) {
            // 再与根局面之前的真实对局历史比较（末位为根局面）。
            // 哈希包含轮次/动作等状态位，不同轮次的轨迹条目不可能误匹配。
            for (int j = ctx.realTrailCount - 1;
                j >= 0 && (ctx.realTrailCount - 1 - j) < 8; --j) {
                if (ctx.realTrail[j] == ctx.positionHistory[ply]) {
                    repeated = true;
                    break;
                }
            }
        }
        if (repeated) {
            ++ctx.stats.repetitionHits;
            int penalty = m_options.repetitionPenalty;
            if (m_options.repetitionLeadScale > 0) {
                // 领先时的重复惩罚加权（2026-10，默认关）：用轮走方视角的静态估值
                // 缩放罚分——领先方重复的代价更大，落后方重复几乎不罚（下限 0），
                // 上限由 repetitionLeadScale 给出。重复节点很稀少，这里的估值代价可忽略。
                const int evalP1 = evaluate(ctx, ply);
                const int evalMover = ctx.board.getTurn() == PLAYER1 ? evalP1 : -evalP1;
                penalty += evalMover / 4;
                penalty = std::max(0, std::min(penalty, m_options.repetitionLeadScale));
            }
            return ctx.board.getTurn() == PLAYER1 ? -penalty : penalty;
        }
    }

    if (depth <= 0) {
        if (m_options.quiescenceSearch) {
            return quiescence(ctx, alpha, beta, ply, 0);
        }
        return evaluate(ctx, ply);
    }

    // 增量哈希校验：常态每 2048 个节点抽验一次，selfcheck 模式逐节点校验。
    // 累加器与全量重算不一致说明差量维护有漏洞，立即中止搜索并置失败标志，
    // 避免错误键值静默污染置换表。
    if (!ctx.board.m_rule.allowRepeatedMills) {
        const bool verifyNow = m_verifyHashAccum
            || ((++ctx.hashVerifyCounter & 2047u) == 0u);
        if (verifyNow && !verifyHardHashAccum(ctx)) {
            ctx.hashVerifyFailed = true;
            m_hashVerifyFailed = true;
            ctx.iterationAborted = true;
            return evaluate(ctx, ply);
        }
    }

    // 将杀距离剪枝曾以"窗口收进 [-WIN_SCORE+ply, WIN_SCORE-ply]、交叉即返回"
    // 的形式整块启用（sprint1 B8，含截断与早退），2026-10 对战实证净负后连同
    // 截断一起删除（与本处 HEAD 原始形态逐位一致）。机制与证据链：
    // AI_ALPHABETA.md §1.4 与 sprint2 报告 S-A。涉及窗口/入库边界的改动勿凭
    // 纯理论复现，须按 README 对战规范 isolate 后重测。

    const int originalAlpha = alpha;
    const int originalBeta = beta;
    const bool maximizing = ctx.board.getTurn() == PLAYER1;

    // 本节点的置换表键只计算一次，probe 与 store 共用。
    // canonical 模式下一次计算要跑 16 个视角哈希，原来 probe/store 各算一遍是纯浪费。
    // 普通哈希分支直接复用重复检测已算好的 plainHashCache（未算过才现算），
    // 出口同样经 mix64 雪崩，与 makeSearchHash(ctx) 逐位等价。
    uint64_t hash = 0;
    if (m_options.hashMode == HashMode::Plain
        || (m_options.hashMode == HashMode::OpeningCanonical
            && ctx.board.getPhase() != GAME_OPENING)) {
        hash = mix64(hasPlainHashCache ? plainHashCache : makePlainHash(ctx));
    }
    else {
        hash = makeSearchHash(ctx);
    }

    int ttValue = 0;
    Move ttMove;
    // 先查置换表：
    // - 精确命中时可以直接复用；
    // - 边界命中时可以先收紧窗口，再决定是否已经足够剪枝；
    // - 命中的最佳走法用于后续走法排序。
    if (probeTransposition(ctx, hash, depth, alpha, beta, ttValue, ttMove, ply)) {
        return ttValue;
    }
    // TT 边界命中会收紧 alpha/beta；本轮走法搜索实际在该收紧后的窗口上进行。
    const int searchAlpha = alpha;
    const int searchBeta = beta;

    // ===== 浅层剪枝（futility，写死阈值，不再新增开关） =====
    // 1) 逆 futility（RFC）：静态估值好到“减去裕度仍出窗口”时直接按估值返回。
    //    裕度按“单步估值最大跨层跳变”定值：一次成三（112）+ 一次提子待提
    //    （220）+ 在盘子差（180）约 500，depth 1/2 分别取 400/700。
    // 2) depth 1 futility：静态分加裕度仍够不到 alpha 的安静走法（排序键
    //    < 2400：不成三，也无 TT/杀手/高历史加成）直接跳过，其子节点就是
    //    静默搜索，安静走法的乐观收益远到不了 +400。
    // 两个守卫避开本游戏的剪枝盲区：
    // - 提子阶段是强制战术，不剪；
    // - 中局轮走方机动性 ≤2 时不做 RFC（困毙/被闷类局面必须搜清，
    //   莫里斯/打三棋的低机动即逼近胜负），对手机动性 ≤2 时不剪安静走法
    //   （一手安静棋可能直接堵死对手取胜）；
    // - 摆满判负规则（打三棋）的开局末期（空位 < 5）不剪，
    //   避免误判“摆满判负”这类就在眼前 2 层内的终局。
    // 全部被剪走法都未搜索时返回静态分加裕度的乐观界（它是该节点值的
    // 合理上界，入库语义为 UPPER），避免把 ±INF 当真值存入置换表。
    int standPat = 0;
    bool haveStandPat = false;
    bool futilitySkipQuiet = false;
    if (depth <= 2 && ctx.board.getAction() != ACTION_CAPTURE) {
        const bool fullBoardRisk = ctx.board.m_rule.fullBoardIsLoss
            && ctx.board.getPhase() == GAME_OPENING
            && POPCOUNT32(~(ctx.board.m_data.player1Board | ctx.board.m_data.player2Board
                | ctx.board.m_data.forbiddenBoard) & ctx.board.m_validBoardMask) < 5u;
        if (!fullBoardRisk) {
            int mobility1 = 0;
            int mobility2 = 0;
            standPat = evaluate(ctx, ply, mobility1, mobility2);
            haveStandPat = true;
            const bool midgame = ctx.board.getPhase() == GAME_MID;
            const int ownMobility = maximizing ? mobility1 : mobility2;
            const int oppMobility = maximizing ? mobility2 : mobility1;
            if (!midgame || ownMobility >= 3) {
                const int margin = depth >= 2 ? 700 : 400;
                if (maximizing) {
                    if (standPat - margin >= beta) {
                        return standPat;
                    }
                }
                else {
                    if (standPat + margin <= alpha) {
                        return standPat;
                    }
                }
            }
            if (depth == 1 && (!midgame || oppMobility >= 3)) {
                futilitySkipQuiet = true;
            }
        }
    }

    MoveList moves;
    generateMoves(ctx, moves);
    if (moves.count == 0) {
        return evaluate(ctx, ply);
    }

    orderMoves(ctx, moves, false, ttMove, ply);

    int bestValue = maximizing ? -INF_SCORE : INF_SCORE;
    Move bestMoveAtNode;
    bool hasBestMove = false;
    bool allMovesPruned = true;

    for (size_t i = 0; i < moves.count; ++i) {
        // depth 1 futility：安静走法（排序键 < 2400，即不成三且无
        // TT/杀手/高历史加成）在静态分加裕度仍够不到 alpha 时跳过。
        // 条件随 alpha 抬高单调成立，循环内逐走法判定。
        if (futilitySkipQuiet && moves.moves[i].order < 2400
            && (maximizing ? standPat + 400 <= alpha : standPat - 400 >= beta)) {
            continue;
        }
        allMovesPruned = false;

        // PVS：首走法用当前窗口搜索；其余走法先以零宽窗口试探，
        // 只有试探值落回 (alpha, beta) 内（可能是更优走法但值不精确）才全窗口重搜。
        // 排序质量越高试探失败率越高，等效子树越小。
        int childAlpha = alpha;
        int childBeta = beta;
        if (m_options.pvSearch && i > 0u
            && (m_options.pvsFix ? (alpha + 1 < beta)
                : (alpha > -INF_SCORE && beta < INF_SCORE))) {
            if (maximizing) {
                childBeta = alpha + 1;
            }
            else {
                childAlpha = beta - 1;
            }
        }

        Snapshot snapshot;
        applyMove(ctx, moves.moves[i], snapshot);
        // 强制提子延伸：走子成三后，走子方进入被迫提子状态，
        // 该强制节点深度不减 1，让“成三→提子→后续”的战术链在主搜索内算清。
        // 只在浅层（depth <= 2，即静默边界前）延伸：
        // 深层延伸会让节点数膨胀数倍，而 depth 0 的地平线已由静默搜索兜底；
        // 有界性：每次延伸后必然伴随提子，盘面子数单调递减。
        const int extension = (m_options.forcedExtension && depth <= 2
            && ctx.board.getAction() == ACTION_CAPTURE) ? 1 : 0;

        // LMR：排序靠后的静默走法先减层试探，失败高再恢复全深。
        // 排序键（order）含静态启发 + TT/杀手/历史加成：
        // 键 < 2400 意味着该走法不成三且没有显著启发加成，才允许减搜。
        // 减搜量随深度与走法序号递增；保证子节点至少剩 1 层（reduction <= depth - 2）。
        int reduction = 0;
        if (m_options.lateMoveReductions && depth >= 3 && i >= 4u
            && moves.moves[i].type != MOVE_CAPTURE && moves.moves[i].order < 2400) {
            reduction = 1 + (depth >= 6 ? 1 : 0) + (i >= 12 ? 1 : 0);
            if (reduction > depth - 2) {
                reduction = depth - 2;
            }
        }

        int value = search(ctx, depth - 1 + extension - reduction,
            childAlpha, childBeta, ply + 1);
        undoMove(ctx, snapshot);

        if (ctx.iterationAborted) {
            return value;
        }

        bool fullWindowVerified = false;
        if (reduction > 0 && value > alpha) {
            // 减搜后恢复全深重搜验证。触发条件两侧同为 value > alpha——**这是
            // 2026-10 实证后的定稿，勿按 negamax "对称"直觉改成 minimizer 看
            // value < beta**：本游戏磨三连/被迫拆子的 tempo 敏感局面里，浅层
            // 减搜的 fail-high 系统性乐观（少看几层看不到后续被逼拆子），
            // minimizer 侧对"已被拒绝"的走法（v ≥ beta）做全深度复验是实打实的
            // 强度保险；改成"仅疑似更优才验证"的教科书语义后，规则0/1/2/3 vs HEAD
            // 决胜局 4:54 全线溃败（详细数据见 benchmark/results/sprint2_2026-10）。
            // 2026-10 简化：复验直接用全窗 (alpha, beta)（lmrFullWindowVerification），
            // 复验即取得全窗值，跳过下面的 PVS 重搜——原先"全深零宽 + 全深全窗"
            // 两次同深度遍历合并为一次，保险语义不变。
            applyMove(ctx, moves.moves[i], snapshot);
            const int verifyAlpha = m_options.lmrFullWindowVerification ? alpha : childAlpha;
            const int verifyBeta = m_options.lmrFullWindowVerification ? beta : childBeta;
            value = search(ctx, depth - 1 + extension, verifyAlpha, verifyBeta, ply + 1);
            undoMove(ctx, snapshot);
            if (ctx.iterationAborted) {
                return value;
            }
            fullWindowVerified = m_options.lmrFullWindowVerification;
        }

        if (m_options.pvSearch && !fullWindowVerified && i > 0u
            && value > alpha && value < beta) {
            // 试探发现可能的更优走法：全窗口重搜取得精确值。
            applyMove(ctx, moves.moves[i], snapshot);
            value = search(ctx, depth - 1 + extension, alpha, beta, ply + 1);
            undoMove(ctx, snapshot);
            if (ctx.iterationAborted) {
                return value;
            }
        }

        if (maximizing) {
            if (value > bestValue) {
                bestValue = value;
                bestMoveAtNode = moves.moves[i];
                hasBestMove = true;
            }
            if (bestValue > alpha) {
                alpha = bestValue;
            }
        }
        else {
            if (value < bestValue) {
                bestValue = value;
                bestMoveAtNode = moves.moves[i];
                hasBestMove = true;
            }
            if (bestValue < beta) {
                beta = bestValue;
            }
        }

        // Alpha-Beta 的核心：
        // 当前节点已经找到一个“至少不比 alpha 差 / 至多不比 beta 好”的选择时，
        // 后续兄弟节点不可能再影响祖先决策，直接停止展开。
        if (alpha >= beta) {
            ++ctx.stats.betaCutoffs;
            // 杀手走法与历史启发：只记录非提子走法，
            // 让相同深度的兄弟节点优先尝试“刚刚剪枝成功”的走法。
            if (moves.moves[i].type != MOVE_CAPTURE && !isSameMove(moves.moves[i], ttMove)) {
                if (!isSameMove(moves.moves[i], ctx.killers[ply][0])) {
                    ctx.killers[ply][1] = ctx.killers[ply][0];
                    ctx.killers[ply][0] = moves.moves[i];
                }
                const int32_t fromIndex = moves.moves[i].from + 1;
                if (fromIndex >= 0 && fromIndex <= BOARD_SIZE) {
                    // 饱和上限 1<<24：moveHistoryBonus 在 4M 起即封顶 500k，
                    // 冻结远超封顶的单元格即可，防止长时限深搜下 int32 溢出（UB）。
                    int32_t& cell = ctx.history[fromIndex][moves.moves[i].to];
                    if (cell < (1 << 24)) {
                        cell += depth * depth;
                    }
                }
            }
            break;
        }
    }

    // 走法被 futility 全部剪掉时，以“静态分 ± 裕度”的乐观界兜底：
    // 该值是节点真值的合理上界（每个被剪走法的收益都到不了 alpha），
    // 入库为 UPPER 语义，不会把 ±INF 当真值污染置换表。
    if (allMovesPruned && haveStandPat) {
        bestValue = maximizing ? standPat + 400 : standPat - 400;
    }

    // ttFlagFix 开启时以探表收紧后的实际搜索窗口（searchAlpha/searchBeta）判定入库 flag；
    // 关闭时沿用旧行为（探表前的 originalAlpha/originalBeta，用于 A/B 隔离）。
    storeTransposition(ctx, hash, depth, bestValue,
        m_options.ttFlagFix ? searchAlpha : originalAlpha,
        m_options.ttFlagFix ? searchBeta : originalBeta,
        hasBestMove ? bestMoveAtNode : Move(), ply);
    return bestValue;
}

int NineChess_AI_AB::quiescence(SearchContext& ctx, int alpha, int beta, int ply, int qdepth)
{
    // 静默搜索：深度耗尽后，只展开“有战术价值”的走法，减轻地平线效应：
    // - 提子阶段：全部提子走法（强制）；
    // - 其它阶段：能形成新三连的落子/移子（即将到来的提子收益）。
    // 链长受 kMaxQuiescenceDepth 限制；提子本身使盘面子数单调递减，因此有界。
    if (qdepth >= kMaxQuiescenceDepth || ctx.board.getPhase() == GAME_OVER) {
        return evaluate(ctx, ply);
    }

    // 节流中断检查（与 search 同频）：超时、外部 quit 或（smpPromptStop 下）主线程已完成时立即停。
    if ((++ctx.nodeCounterForTime & 1023u) == 0u
        && (m_requiredQuit.load() || isTimeUp()
            || (m_options.smpPromptStop && m_masterDone.load()))) {
        ctx.iterationAborted = true;
        return evaluate(ctx, ply);
    }

    const bool maximizing = ctx.board.getTurn() == PLAYER1;
    // 强制提子节点（走子成三后必须提子）不允许“不提子”的 stand-pat：
    // 旧实现先按静态评估做 stand-pat 截断，或在全部提子较差时返回静态分，
    // 等价于允许非法停着，并把“不提子”的乐观/悲观界写进窗口。开关默认关
    // （旧行为，A/B 用）；开启后该节点必须以实际提子结果更新 best，
    // 仅在无合法提子时回退静态评估。
    const bool skipStandPat = m_options.quiescenceStrictCapture
        && ctx.board.getAction() == ACTION_CAPTURE;
    int best = 0;
    if (!skipStandPat) {
        best = evaluate(ctx, ply);
        if (maximizing) {
            if (best >= beta) {
                return best;
            }
            if (best > alpha) {
                alpha = best;
            }
        }
        else {
            if (best <= alpha) {
                return best;
            }
            if (best < beta) {
                beta = best;
            }
        }
    }
    else {
        // 修正语义：从“最差界”出发，best 只能被真实提子结果改善。
        best = maximizing ? -INF_SCORE : INF_SCORE;
    }

    MoveList moves;
    if (ctx.board.getAction() == ACTION_CAPTURE) {
        // 提子阶段是强制走法，全部展开；生成时已带静态启发分，
        // 按分数降序尝试可更早触发静默截断（旧实现算了分却从不排序）。
        generateCaptureMoves(ctx, moves);
        std::sort(moves.moves.begin(),
            moves.moves.begin() + static_cast<std::ptrdiff_t>(moves.count),
            [](const Move& lhs, const Move& rhs) {
                return lhs.order > rhs.order;
            });
    }
    else {
        // 其它阶段只展开“能形成新三连”的走法（即将到来的提子收益）。
        // 生成路径与旧的“全量生成再过滤”逐条等价，但跳过静态启发打分。
        generateTacticalMoves(ctx, moves);
    }
    if (moves.count == 0) {
        // 非提子节点本来就走 stand-pat（best=静态分），此处回退与其一致；
        // 强制提子节点理论上必有提子，防御性兜底避免返回 ±INF。
        return evaluate(ctx, ply);
    }

    for (size_t i = 0; i < moves.count; ++i) {
        Snapshot snapshot;
        applyMove(ctx, moves.moves[i], snapshot);
        const int value = quiescence(ctx, alpha, beta, ply + 1, qdepth + 1);
        undoMove(ctx, snapshot);

        if (ctx.iterationAborted) {
            return value;
        }

        if (maximizing) {
            if (value > best) {
                best = value;
            }
            if (best > alpha) {
                alpha = best;
            }
        }
        else {
            if (value < best) {
                best = value;
            }
            if (best < beta) {
                beta = best;
            }
        }

        if (alpha >= beta) {
            break;
        }
    }

    return best;
}

int NineChess_AI_AB::evaluate(SearchContext& ctx, int ply) const
{
    int mobility1 = 0;
    int mobility2 = 0;
    return evaluate(ctx, ply, mobility1, mobility2);
}

int NineChess_AI_AB::evaluate(SearchContext& ctx, int ply,
    int& outMobility1, int& outMobility2) const
{
    outMobility1 = 0;
    outMobility2 = 0;
    if (ctx.board.getPhase() == GAME_OVER) {
        return evaluateTerminal(ctx, ply);
    }

    const EvalWeights& w = m_weights;

    // 掩码算一次、全函数共享（原先各 helper 各算一遍）。
    const uint32_t board1 = ctx.board.boardOf(PLAYER1) & ctx.board.m_validBoardMask;
    const uint32_t board2 = ctx.board.boardOf(PLAYER2) & ctx.board.m_validBoardMask;
    const uint32_t occupied =
        (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
        & ctx.board.m_validBoardMask;

    const int onBoard1 = static_cast<int>(POPCOUNT32(board1));
    const int onBoard2 = static_cast<int>(POPCOUNT32(board2));
    const int inHand1 = static_cast<int>(ctx.board.getPlayer1InHand());
    const int inHand2 = static_cast<int>(ctx.board.getPlayer2InHand());
    const int onBoardDiff = onBoard1 - onBoard2;
    const int inHandDiff = inHand1 - inHand2;

    // 双方总子力（在盘 + 手牌）：胜利临近压力、步数急迫项与飞子折减共用。
    // 在盘子数直接复用上面已掩码棋盘的 popcount，免去 getPlayerXOnBoardCount 重算。
    const int total1 = onBoard1 + inHand1;
    const int total2 = onBoard2 + inHand2;

    // 可提三连、活二、成三点、三连中棋子统计：单遍线扫描同时算齐双方
    // （旧实现每方各扫一遍全部连线）；编号规则下，历史中已登记过的
    // 同编号三连不再视为可提三连。
    // 休眠项（双三连/三连保护）默认权重为 0：此时不必统计成三点与三连掩码。
    const bool collectExtras = (w.forkThreat != 0 || w.millSafety != 0);
    MillScan scanP1;
    MillScan scanP2;
    countMillsBothSides(ctx, occupied, scanP1, scanP2, collectExtras);
    const int millDiff = scanP1.claimable - scanP2.claimable;
    const int openMillDiff = scanP1.openMills - scanP2.openMills;
    const int forkPoint1 = scanP1.forkPoints;
    const int forkPoint2 = scanP2.forkPoints;
    // 三连保护默认关（权重 0）：此时不必统计"处于己方三连中的棋子"（省两个 popcount）。
    const int inMillDiff = w.millSafety != 0
        ? static_cast<int>(POPCOUNT32(board1 & scanP1.inMillMask))
            - static_cast<int>(POPCOUNT32(board2 & scanP2.inMillMask))
        : 0;
    // 点位结构价值：注意直线规则"每点恒 2 条线"并不意味着该项恒 0——
    // Σ(穿线数) = 2 × 己方在盘子数，因此该项实际等价于"物质差 ×2×pointValueWeight"
    // （默认 16 时相当于给物质再加 32/子）。这是历史既有行为，暂不改动，只在此注明。
    const int pointValueDiff = ctx.board.m_rule.hasDiagonalLines
        ? (countPointValue(ctx, board1) - countPointValue(ctx, board2))
        : (2 * onBoardDiff);

    int mobility1 = 0;
    int mobility2 = 0;
    if (ctx.board.getPhase() == GAME_MID) {
        mobility1 = countMobility(ctx, PLAYER1, occupied);
        mobility2 = countMobility(ctx, PLAYER2, occupied);
    }
    // 飞子折减（2026-10，默认关）：飞子方=子数×空位，3 子对 4 子时可达 ≈7 颗子的量级。
    // 仅当飞子方总子力不占优（再被提一子即负）时折减，抑制"故意掉到 3 子换飞子"。
    if (m_options.flyingMobilityWhenBehind >= 0 && m_options.flyingMobilityWhenBehind < 1000) {
        const int scale = m_options.flyingMobilityWhenBehind;
        if (mobility1 > 0 && ctx.board.canFly(PLAYER1) && total1 <= total2) {
            mobility1 = mobility1 * scale / 1000;
        }
        if (mobility2 > 0 && ctx.board.canFly(PLAYER2) && total2 <= total1) {
            mobility2 = mobility2 * scale / 1000;
        }
    }
    const int mobilityDiff = mobility1 - mobility2;
    outMobility1 = mobility1;
    outMobility2 = mobility2;

    // 博弈阶段插值：phaseT ∈ [0, 256]，256 = 纯开局权重，0 = 纯中局权重。
    // tapered 模式下按“剩余手牌比例”连续过渡，消除摆子结束那一刻的估值跳变；
    // 传统模式下按阶段硬切换（OPENING/NOTSTARTED = 256，MID = 0），行为与旧版一致。
    int32_t phaseT = 256;
    if (m_options.taperedEval) {
        const int32_t piecesPerSide = static_cast<int32_t>(ctx.board.m_rule.piecesPerSide);
        const int32_t totalInHand = static_cast<int32_t>(inHand1 + inHand2);
        phaseT = piecesPerSide > 0
            ? std::min<int32_t>(256, totalInHand * 256 / (2 * piecesPerSide))
            : 0;
    }
    else if (ctx.board.getPhase() != GAME_NOTSTARTED
        && ctx.board.getPhase() != GAME_OPENING) {
        phaseT = 0;
    }
    const auto blend = [phaseT](int32_t openingWeight, int32_t midWeight) -> int32_t {
        return (openingWeight * phaseT + midWeight * (256 - phaseT)) / 256;
    };

    int score = 0;
    score += onBoardDiff * blend(w.openingMaterial, w.midMaterial);
    score += inHandDiff * w.openingInHand;
    score += millDiff * blend(w.openingMill, w.midMill);
    score += openMillDiff * blend(w.openingOpenMill, w.midOpenMill);
    score += mobilityDiff * w.midMobility;

    // 被闷杀压力：对手机动性枯竭时陡峭加分（blockedIsLoss 规则下低机动
    // 逼近胜负；规则 2 被闷为轮空，价值较低，由权重表区分）。
    // 默认权重 0，经 vs 对抗 A/B 验证后再定值。
    if (w.stalematePressure != 0 && ctx.board.getPhase() == GAME_MID) {
        if (mobility2 <= 3) {
            score += (4 - mobility2) * w.stalematePressure;
        }
        if (mobility1 <= 3) {
            score -= (4 - mobility1) * w.stalematePressure;
        }
    }

    // 双三连威胁：成三点 ≥2 时每个"额外"成三点加一份分——
    // 对手一手只能堵一个点，互不相同的成三点才是真威胁；
    // 开局/中局都适用（摆子阶段的活二是主要威胁形态）。
    // 默认权重 0，经 vs 对抗 A/B 验证后再定值。
    if (w.forkThreat != 0) {
        const int forkBonus1 = forkPoint1 >= 2 ? forkPoint1 - 1 : 0;
        const int forkBonus2 = forkPoint2 >= 2 ? forkPoint2 - 1 : 0;
        score += (forkBonus1 - forkBonus2) * w.forkThreat;
    }

    // 封闭三连保护：处于己方三连中的棋子按规则不可被提（除非全部在三连中），
    // 是真实的子力安全度量；编号规则下已登记的三连同样保护棋子。
    // 默认权重 0，经 vs 对抗 A/B 验证后再定值。
    if (w.millSafety != 0) {
        score += inMillDiff * w.millSafety;
    }

    // 点位结构价值：优先占据穿线更多的点位（边中点 > 角点）。
    score += pointValueDiff * m_options.pointValueWeight;

    if (ctx.board.getAction() == ACTION_CAPTURE) {
        const int captureBonus =
            blend(w.captureOpening, w.captureMid)
            * static_cast<int>(ctx.board.getPendingCaptures());
        score += ctx.board.getTurn() == PLAYER1 ? captureBonus : -captureBonus;
    }

    // 胜利临近压力：判负条件是“在盘 + 手牌”总数低于 minPiecesToSurvive，
    // 对手总数逼近该线时逐子加分，促使优势方主动转化子力优势，
    // 而不是把局面磨到步数上限平局（实测深度 8 自对弈平局率约九成）。
    if (m_options.winPressureWeight != 0) {
        const uint32_t threshold = ctx.board.m_rule.minPiecesToSurvive + 2u;
        const int pressure1 = total2 <= static_cast<int>(threshold)
            ? (static_cast<int>(threshold) - total2 + 1) * m_options.winPressureWeight
            : 0;
        const int pressure2 = total1 <= static_cast<int>(threshold)
            ? (static_cast<int>(threshold) - total1 + 1) * m_options.winPressureWeight
            : 0;
        score += pressure1 - pressure2;
    }

    // 步数上限急迫分：接近限步判和时，子力领先方每一子优势的“剩余价值”
    // 随步数耗尽递减——领先方必须尽快转化，否则按平局计。
    // 提示值由控制层传入（模型层不感知限步），搜索内按 ply 递减近似；
    // 领先子数封顶 3，避免大优局面过度冒险。
    if (m_options.stepsRemainingHint > 0) {
        const int remaining = std::max(1, m_options.stepsRemainingHint - ply);
        constexpr int kUrgencySpan = 24;
        if (remaining < kUrgencySpan) {
            const int lead = std::max(-3, std::min(3, total1 - total2));
            score += lead * (kUrgencySpan - remaining) * 8;
        }
    }

    return clampScore(score, -WIN_SCORE + ply, WIN_SCORE - ply);
}

int NineChess_AI_AB::evaluateTerminal(SearchContext& ctx, int ply) const
{
    if (ctx.board.getWinner() == PLAYER1) {
        return WIN_SCORE - ply;
    }
    if (ctx.board.getWinner() == PLAYER2) {
        return -WIN_SCORE + ply;
    }
    return 0;
}

void NineChess_AI_AB::generateMoves(SearchContext& ctx, MoveList& list) const
{
    list.count = 0;
    if (ctx.board.getPhase() == GAME_OVER) {
        return;
    }

    if (ctx.board.getAction() == ACTION_CAPTURE) {
        generateCaptureMoves(ctx, list);
        return;
    }

    if (ctx.board.getPhase() == GAME_NOTSTARTED || ctx.board.getPhase() == GAME_OPENING) {
        generateOpeningMoves(ctx, list);
        return;
    }

    if (ctx.board.getPhase() == GAME_MID) {
        if (ctx.board.getAction() == ACTION_PLACE && ctx.board.isValidPos(ctx.board.m_selectedPos)) {
            generateMovesFromSelected(ctx, list, ctx.board.m_selectedPos);
        }
        else {
            generateMidMoves(ctx, list);
        }
    }
}

void NineChess_AI_AB::generateOpeningMoves(SearchContext& ctx, MoveList& list) const
{
    const uint32_t occupied =
        (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
        & ctx.board.m_validBoardMask;
    uint32_t empty = (~occupied) & ctx.board.m_validBoardMask;

    while (empty != 0u && list.count < MoveList::MAX_COUNT) {
        const int32_t pos = CTZ32(empty);
        Move& move = list.moves[list.count++];
        move.type = MOVE_PLACE;
        move.from = -1;
        move.to = static_cast<int8_t>(pos);
        move.order = static_cast<int32_t>(scorePlaceOrShiftMove(ctx, -1, pos));
        empty &= empty - 1u;
    }
}

void NineChess_AI_AB::generateMidMoves(SearchContext& ctx, MoveList& list) const
{
    const NineChess::Players turn = ctx.board.getTurn();
    uint32_t pieces = ctx.board.boardOf(turn) & ctx.board.m_validBoardMask;

    while (pieces != 0u && list.count < MoveList::MAX_COUNT) {
        const int32_t fromPos = CTZ32(pieces);
        generateMovesFromSelected(ctx, list, fromPos);
        pieces &= pieces - 1u;
    }
}

void NineChess_AI_AB::generateMovesFromSelected(SearchContext& ctx, MoveList& list, int32_t fromPos) const
{
    if (!ctx.board.isValidPos(fromPos)) {
        return;
    }

    const NineChess::Players turn = ctx.board.getTurn();
    const uint32_t occupied =
        (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
        & ctx.board.m_validBoardMask;
    const uint32_t empty = (~occupied) & ctx.board.m_validBoardMask;
    uint32_t targets = 0u;

    if (ctx.board.canFly(turn)) {
        targets = empty;
    }
    else {
        targets = ctx.board.m_moveMask[fromPos] & empty & ctx.board.m_validBoardMask;
    }

    while (targets != 0u && list.count < MoveList::MAX_COUNT) {
        const int32_t toPos = CTZ32(targets);
        Move& move = list.moves[list.count++];
        move.type = MOVE_SHIFT;
        move.from = static_cast<int8_t>(fromPos);
        move.to = static_cast<int8_t>(toPos);
        move.order = static_cast<int32_t>(scorePlaceOrShiftMove(ctx, fromPos, toPos));
        targets &= targets - 1u;
    }
}

void NineChess_AI_AB::generateCaptureMoves(SearchContext& ctx, MoveList& list) const
{
    const NineChess::Players defender = NineChess::opponentOf(ctx.board.getTurn());
    uint32_t targets = ctx.board.boardOf(defender) & ctx.board.m_validBoardMask;

    if (!ctx.board.isAllInMills(defender)) {
        uint32_t filtered = 0u;
        uint32_t bits = targets;
        while (bits != 0u) {
            const int32_t pos = CTZ32(bits);
            if (!ctx.board.isPieceInMill(pos)) {
                filtered |= NineChess::bitOf(pos);
            }
            bits &= bits - 1u;
        }
        targets = filtered;
    }

    while (targets != 0u && list.count < MoveList::MAX_COUNT) {
        const int32_t pos = CTZ32(targets);
        Move& move = list.moves[list.count++];
        move.type = MOVE_CAPTURE;
        move.from = -1;
        move.to = static_cast<int8_t>(pos);
        move.order = static_cast<int32_t>(scoreCaptureMove(ctx, pos));
        targets &= targets - 1u;
    }
}

void NineChess_AI_AB::generateTacticalMoves(SearchContext& ctx, MoveList& list) const
{
    // 静默搜索专用走法生成：只产出“能形成新三连”的落子/走子。
    // 与旧实现“generateMoves 全量生成（含静态启发打分）再按成三过滤”
    // 逐条等价——同样的遍历顺序（目标点位升序）、同样的成三判定
    // （countClaimableMillsAfterOccupy，编号规则含历史登记剔除）——
    // 但完全跳过静态打分（静默搜索不排序落子/走子，打分是纯浪费）。
    list.count = 0;
    if (ctx.board.getPhase() == GAME_OVER) {
        return;
    }

    if (ctx.board.getAction() == ACTION_CAPTURE) {
        generateCaptureMoves(ctx, list);
        return;
    }

    const NineChess::Players turn = ctx.board.getTurn();

    if (ctx.board.getPhase() == GAME_NOTSTARTED || ctx.board.getPhase() == GAME_OPENING) {
        const uint32_t occupied =
            (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
            & ctx.board.m_validBoardMask;
        uint32_t empty = (~occupied) & ctx.board.m_validBoardMask;

        while (empty != 0u && list.count < MoveList::MAX_COUNT) {
            const int32_t pos = CTZ32(empty);
            if (countClaimableMillsAfterOccupy(ctx, turn, -1, pos) > 0) {
                Move& move = list.moves[list.count++];
                move.type = MOVE_PLACE;
                move.from = -1;
                move.to = static_cast<int8_t>(pos);
                move.order = 0;
            }
            empty &= empty - 1u;
        }
        return;
    }

    if (ctx.board.getPhase() == GAME_MID) {
        if (ctx.board.getAction() == ACTION_PLACE && ctx.board.isValidPos(ctx.board.m_selectedPos)) {
            appendMillFormingShifts(ctx, list, ctx.board.m_selectedPos);
        }
        else {
            uint32_t pieces = ctx.board.boardOf(turn) & ctx.board.m_validBoardMask;
            while (pieces != 0u && list.count < MoveList::MAX_COUNT) {
                const int32_t fromPos = CTZ32(pieces);
                appendMillFormingShifts(ctx, list, fromPos);
                pieces &= pieces - 1u;
            }
        }
    }
}

void NineChess_AI_AB::appendMillFormingShifts(SearchContext& ctx, MoveList& list, int32_t fromPos) const
{
    // generateTacticalMoves 的中局子步骤：从 fromPos 出发，只收“移过去即成三”的落点。
    const uint32_t occupied =
        (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
        & ctx.board.m_validBoardMask;
    const uint32_t empty = (~occupied) & ctx.board.m_validBoardMask;
    uint32_t targets = ctx.board.canFly(ctx.board.getTurn())
        ? empty
        : ctx.board.m_moveMask[fromPos] & empty & ctx.board.m_validBoardMask;

    while (targets != 0u && list.count < MoveList::MAX_COUNT) {
        const int32_t toPos = CTZ32(targets);
        if (countClaimableMillsAfterOccupy(ctx, ctx.board.getTurn(), fromPos, toPos) > 0) {
            Move& move = list.moves[list.count++];
            move.type = MOVE_SHIFT;
            move.from = static_cast<int8_t>(fromPos);
            move.to = static_cast<int8_t>(toPos);
            move.order = 0;
        }
        targets &= targets - 1u;
    }
}

int32_t NineChess_AI_AB::orderKey(SearchContext& ctx, const Move& move, bool isRoot,
    const Move& ttMove, int ply) const
{
    // 返回完整排序键：静态启发分（move.order）+ TT/杀手/历史加成。
    // 全部加成都在 int32 范围内（TT 4M + 杀手 3M + 历史 0.5M + 静态 < 1M）。
    // 调用方（orderMoves）保证每个走法只调用一次，结果直接写回 move.order，
    // 排序阶段退化为纯整数比较（旧实现每次比较重算两个 key，是纯浪费）。
    // 根节点（isRoot）只用静态启发分：既不套用 TT/杀手/历史，也不把上一迭代
    // 的最佳走法置顶（2026-09-13 移除）——置顶会让“分差内并列时永远沿用上一
    // 迭代的走法”成为确定性偏置，与根节点随机的多样性目标冲突；每次迭代的
    // 最佳走法由 searchRoot 的搜索结果本身给出，不依赖排序置顶。
    int32_t key = move.order;
    if (!isRoot) {
        if (isSameMove(move, ttMove)) {
            key += 4000000;
        }
        else if (isSameMove(move, ctx.killers[ply][0])) {
            key += 3000000;
        }
        else if (isSameMove(move, ctx.killers[ply][1])) {
            key += 2900000;
        }
        else if (move.type != MOVE_CAPTURE) {
            key += moveHistoryBonus(ctx, move);
        }
    }
    return key;
}

int NineChess_AI_AB::moveHistoryBonus(SearchContext& ctx, const Move& move) const
{
    if (move.from < -1 || move.from >= BOARD_SIZE
        || move.to < 0 || move.to >= BOARD_SIZE) {
        return 0;
    }
    const int32_t value = ctx.history[move.from + 1][move.to];
    if (value <= 0) {
        return 0;
    }
    return std::min<int32_t>(value / 8, 500000);
}

uint64_t NineChess_AI_AB::canonicalMoveKey(const Move& move) const
{
    // 对 16 个等价视角取 (type, from, to) 的最小编码：
    // 互为对称的两步走法会得到相同的类 key，用于根节点分组排序。
    // 注意这里只做点位查表，不涉及局面哈希，开销可以忽略。
    uint64_t best = UINT64_MAX;
    for (size_t s = 0; s < m_symmetry.count(); ++s) {
        const SymmetryVariant& symmetry = m_symmetry.variant(s);
        const int32_t from = move.from >= 0
            ? symmetry.posMap[static_cast<size_t>(move.from)] : -1;
        const int32_t to = symmetry.posMap[static_cast<size_t>(move.to)];
        const uint64_t key = static_cast<uint64_t>(move.type)
            | (static_cast<uint64_t>(from + 1) << 8)
            | (static_cast<uint64_t>(to + 1) << 16);
        if (key < best) {
            best = key;
        }
    }
    return best;
}

void NineChess_AI_AB::orderMoves(SearchContext& ctx, MoveList& list, bool isRoot,
    const Move& ttMove, int ply,
    const std::vector<std::pair<Move, int>>* prevScores) const
{
    const size_t count = list.count;

    if (isRoot && m_options.hashMode != HashMode::Plain) {
        // 根节点排序（两层）：
        // 1) PV 排序（2026-10）：上一迭代的根走法分数优先，最可能的最优着法排最前。
        //    旧实现每轮迭代都退回纯静态序，aspiration 窗口的首次搜索常落在差着法上，
        //    触发 fail-low 后的多次放宽重搜，是迭代加深收益的主要漏损点。
        //    这里只用分数排序、不参与最终选择，因此与根节点随机性不冲突。
        // 2) 其余走法沿用对称分组：组间按组内最高排序键，组内按排序键降序，
        //    使互为对称的走法相邻展开，先搜索的成员填充置换表供同类后续成员命中。
        const bool rootMaximizing = ctx.board.getTurn() == PLAYER1;
        struct KeyedMove {
            Move move;
            uint64_t cls = 0u;
            int64_t key = 0;
            int64_t groupMax = 0;
            int64_t pv = 0;
            bool hasPv = false;
        };
        std::vector<KeyedMove> items;
        items.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const Move& move = list.moves[i];
            KeyedMove item;
            item.move = move;
            item.cls = canonicalMoveKey(move);
            item.key = orderKey(ctx, move, true, ttMove, ply);
            if (prevScores != nullptr && !prevScores->empty()) {
                for (const auto& entry : *prevScores) {
                    if (isSameMove(entry.first, move)) {
                        // 分数是 P1 视角；根方视角下后手要取反。
                        item.pv = rootMaximizing ? entry.second : -entry.second;
                        item.hasPv = true;
                        break;
                    }
                }
            }
            items.push_back(item);
        }
        for (size_t i = 0; i < count; ++i) {
            int64_t best = items[i].key;
            for (size_t j = 0; j < count; ++j) {
                if (items[j].cls == items[i].cls && items[j].key > best) {
                    best = items[j].key;
                }
            }
            items[i].groupMax = best;
        }
        std::sort(items.begin(), items.end(),
            [](const KeyedMove& lhs, const KeyedMove& rhs) {
                if (lhs.hasPv != rhs.hasPv) {
                    return lhs.hasPv;
                }
                if (lhs.hasPv && lhs.pv != rhs.pv) {
                    return lhs.pv > rhs.pv;
                }
                if (lhs.groupMax != rhs.groupMax) {
                    return lhs.groupMax > rhs.groupMax;
                }
                if (lhs.cls != rhs.cls) {
                    return lhs.cls < rhs.cls;
                }
                return lhs.key > rhs.key;
            });
        for (size_t i = 0; i < count; ++i) {
            list.moves[i] = items[i].move;
        }
        return;
    }

    // 普通路径：先把完整排序键写回每个走法的 order 字段（每走法一次），
    // 再按该字段降序排序——比较退化为纯整数比较，不再重算 key。
    for (size_t i = 0; i < count; ++i) {
        Move& move = list.moves[i];
        move.order = orderKey(ctx, move, isRoot, ttMove, ply);
    }
    std::sort(list.moves.begin(), list.moves.begin() + static_cast<std::ptrdiff_t>(count),
        [](const Move& lhs, const Move& rhs) {
            return lhs.order > rhs.order;
        });
}

int NineChess_AI_AB::scorePlaceOrShiftMove(SearchContext& ctx, int32_t fromPos, int32_t toPos) const
{
    // 静态启发分（数值与旧版“四个独立 helper 各自扫线”完全一致）：
    //   成三 ×2400 / 活二 ×240 / 阻断对手威胁 ×180 / 穿线数 ×48 / 拆己方三连 −160。
    // 融合实现：一趟扫描 toPos 穿过的线（≤3 条），同时算齐前四项；
    // 掩码类（own/opp/occupied 及其“走后”版本）只算一次共享，
    // 省去每个 helper 重复取棋盘、重复按位与的开销（走法生成每节点必经）。
    const NineChess::Players turn = ctx.board.getTurn();
    const NineChess::Players opponent = NineChess::opponentOf(turn);

    const uint32_t own = ctx.board.boardOf(turn) & ctx.board.m_validBoardMask;
    const uint32_t opp = ctx.board.boardOf(opponent) & ctx.board.m_validBoardMask;
    const uint32_t occupied =
        (ctx.board.m_data.player1Board | ctx.board.m_data.player2Board | ctx.board.m_data.forbiddenBoard)
        & ctx.board.m_validBoardMask;

    // “走后”的己方棋盘与占用棋盘：编号规则的成三判定与活二判定共用。
    uint32_t ownAfter = own;
    uint32_t occAfter = occupied;
    if (fromPos >= 0) {
        const uint32_t fromBit = NineChess::bitOf(fromPos);
        ownAfter &= ~fromBit;
        occAfter &= ~fromBit;
    }
    const uint32_t toBit = NineChess::bitOf(toPos);
    ownAfter |= toBit;
    occAfter |= toBit;

    int claimable = 0;
    int openAfter = 0;
    int blockedThreats = 0;
    int linesThrough = 0;
    for (uint32_t index = 0; index < ctx.board.m_posLineCount[toPos]; ++index) {
        const int32_t lineId = ctx.board.m_posLineIds[toPos][index];
        if (lineId < 0) {
            continue;
        }
        const uint32_t mask = ctx.board.m_lineMasks[lineId];

        const uint32_t ownAfterBits = ownAfter & mask;
        if (ownAfterBits == mask) {
            // 编号规则：历史中已登记过的同编号三连不能再提子，不计入
            // （与 countClaimableMillsAfterOccupy 同一判定）。
            if (ctx.board.m_rule.allowRepeatedMills
                || !isHypotheticalMillInHistory(ctx, turn,
                    static_cast<uint32_t>(lineId), fromPos, toPos)) {
                ++claimable;
            }
        }
        else if (POPCOUNT32(ownAfterBits) == 2u && POPCOUNT32(occAfter & mask) == 2u) {
            ++openAfter;
        }

        if (POPCOUNT32(opp & mask) == 2u && POPCOUNT32(occupied & mask) == 2u) {
            ++blockedThreats;
        }
        linesThrough += static_cast<int>(POPCOUNT32(own & mask));
    }

    int score = claimable * 2400;
    score += openAfter * 240;
    score += blockedThreats * 180;
    score += linesThrough * 48;

    if (fromPos >= 0) {
        score -= static_cast<int>(ctx.board.countMillsAt(fromPos)) * 160;
    }

    return score;
}

int NineChess_AI_AB::scoreCaptureMove(SearchContext& ctx, int32_t pos) const
{
    const NineChess::Players defender = NineChess::opponentOf(ctx.board.getTurn());
    int score = 3000;
    score += countLinesThroughPos(ctx, defender, pos) * 128;
    score += static_cast<int>(ctx.board.countMillsAt(pos)) * 64;
    score += static_cast<int>(ctx.board.m_posLineCount[pos]) * 32;
    return score;
}

void NineChess_AI_AB::applyMove(SearchContext& ctx, const Move& move, Snapshot& snapshot)
{
    // 逐字段快照，不整体拷贝 ChessData：
    // 编号规则的 millHistory 是 std::vector，整体拷贝会让每个节点两次堆分配，
    // 是九连棋 NPS 低于普通规则的主要原因之一。搜索期间该表只会被
    // addNewMills() 追加，记录长度即可在回溯时完整恢复。
    NineChess::ChessData& data = ctx.board.m_data;
    snapshot.status = data.status;
    snapshot.player1Board = data.player1Board;
    snapshot.player2Board = data.player2Board;
    snapshot.forbiddenBoard = data.forbiddenBoard;
    for (int i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
        snapshot.numberBoards[i] = data.numberBoards[i];
    }
    snapshot.millHistorySize = data.millHistory.size();
    snapshot.hardLayerAccum = ctx.hardLayerAccum;
    snapshot.hardHistoryAccum = ctx.hardHistoryAccum;
    snapshot.winner = ctx.board.m_winner;
    snapshot.selectedPos = ctx.board.m_selectedPos;

    switch (move.type)
    {
    case MOVE_PLACE:
        ctx.board.placeFast(move.to);
        break;
    case MOVE_SHIFT:
        if (ctx.board.getAction() == ACTION_CHOOSE) {
            ctx.board.chooseFast(move.from);
        }
        ctx.board.placeFast(move.to);
        break;
    case MOVE_CAPTURE:
        ctx.board.captureFast(move.to);
        break;
    default:
        break;
    }

    // 编号规则：按差量更新 hard 哈希累加器。
    // 层项：变化的层 XOR 掉旧项、并入新项；历史项：XOR 并入本步追加的记录。
    // lite 规则的 millHistory 恒为空、编号层恒为 0，直接跳过。
    if (!ctx.board.m_rule.allowRepeatedMills) {
        for (int i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
            const uint32_t oldLayer = snapshot.numberBoards[i];
            const uint32_t newLayer = data.numberBoards[i];
            if (oldLayer == newLayer) {
                continue;
            }
            ctx.hardLayerAccum ^= hardHashLayerTerm(oldLayer, snapshot.player1Board,
                snapshot.player2Board, static_cast<uint32_t>(i))
                ^ hardHashLayerTerm(newLayer, data.player1Board,
                    data.player2Board, static_cast<uint32_t>(i));
        }
        for (size_t k = snapshot.millHistorySize; k < data.millHistory.size(); ++k) {
            ctx.hardHistoryAccum ^= hardHashHistoryTerm(data.millHistory[k]);
            // 历史三连查表同步：本步新登记的三连计数 +1。
            ++ctx.millKeySeen[data.millHistory[k]];
        }
    }
}

void NineChess_AI_AB::undoMove(SearchContext& ctx, const Snapshot& snapshot)
{
    NineChess::ChessData& data = ctx.board.m_data;
    data.status = snapshot.status;
    data.player1Board = snapshot.player1Board;
    data.player2Board = snapshot.player2Board;
    data.forbiddenBoard = snapshot.forbiddenBoard;
    for (int i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
        data.numberBoards[i] = snapshot.numberBoards[i];
    }
    // millHistory 只增不减，长度回滚即可覆盖搜索路径上的全部变化；
    // 回滚前先把将被截断的历史三连在查表里计数 -1，保持同步。
    if (!ctx.board.m_rule.allowRepeatedMills
        && data.millHistory.size() > snapshot.millHistorySize) {
        for (size_t k = snapshot.millHistorySize; k < data.millHistory.size(); ++k) {
            --ctx.millKeySeen[data.millHistory[k]];
        }
        data.millHistory.resize(snapshot.millHistorySize);
    }
    // 增量累加器与局面快照严格同步回滚。
    ctx.hardLayerAccum = snapshot.hardLayerAccum;
    ctx.hardHistoryAccum = snapshot.hardHistoryAccum;
    ctx.board.m_winner = snapshot.winner;
    ctx.board.m_selectedPos = snapshot.selectedPos;
}

void NineChess_AI_AB::unpackTTMove(uint32_t metaA, Move& ttMove)
{
    const uint32_t moveType = (metaA >> TTStore::TT_TYPE_SHIFT) & 0x3u;
    if (moveType == MOVE_NONE) {
        return;
    }
    ttMove.type = static_cast<MoveType>(moveType);
    const uint32_t packedFrom = (metaA >> TTStore::TT_FROM_SHIFT) & 0x1fu;
    const uint32_t packedTo = (metaA >> TTStore::TT_TO_SHIFT) & 0x1fu;
    ttMove.from = packedFrom == 0u ? -1 : static_cast<int8_t>(packedFrom - 1u);
    ttMove.to = packedTo == 0u ? -1 : static_cast<int8_t>(packedTo - 1u);
}

bool NineChess_AI_AB::probeTransposition(SearchContext& ctx, uint64_t hash, int depth,
    int& alpha, int& beta, int& value, Move& ttMove, int ply) const
{
    // 哈希模式说明见 makeSearchHash()：hash 已由调用方算好传入（已雪崩混合）。
    // 分片由哈希低 8 位路由，桶由第 8~18 位索引，桶内 2 槽依次探测。
    TTStore& store = *m_tt;
    TTStore::Shard& shard = store.shards[hash & (TTStore::SHARD_COUNT - 1u)];
    TTStore::TTBucket& bucket =
        shard.buckets[(hash >> 8) & (TTStore::BUCKET_COUNT - 1u)];
    std::lock_guard<std::mutex> lock(shard.mutex);

    ++ctx.stats.ttProbes;

    TTStore::TTSlot* slot = nullptr;
    for (TTStore::TTSlot& candidate : bucket.slotArray) {
        if (candidate.key == hash) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        return false;
    }

    // 解包打包字段（位布局见 TTStore 注释）。
    const uint32_t metaA = slot->metaA;
    const uint32_t metaB = slot->metaB;
    const int storedDepth = static_cast<int>(metaB & 0xffu);

    if (storedDepth < depth) {
        // 浅条目的分值不可用（深度不足）。开关开启时仍解出最佳走法作排序提示：
        // 迭代加深下“上一轮 d-1 的最优走法”正是当前 d 最需要的排序信息。
        // 分值/窗口/代数一概不动，也不计入 ttHits（那仅统计可用命中）。
        if (m_options.ttMoveFromShallow) {
            unpackTTMove(metaA, ttMove);
        }
        return false;
    }

    // 只有“深度可用”的命中才刷新代数；
    // 不可用的浅条目保持旧代数，让它们能按老化规则自然淘汰。
    slot->metaB = (metaB & ~TTStore::TT_GEN_MASK)
        | ((m_generation & 0xffffu) << TTStore::TT_GEN_SHIFT);

    ++ctx.stats.ttHits;
    value = static_cast<int16_t>(metaA & 0xffffu);

    // 胜负分换算回绝对距离（见 storeTransposition 的入库换算说明）：
    // 入库值是“距存储节点的相对距离”，当前命中发生在另一个 ply 上，
    // 不换算会让取胜/失败距离恒偏乐观（早出 ply 差）。
    if (value > WIN_SCORE - kMaxPly) {
        value -= ply;
    }
    else if (value < -(WIN_SCORE - kMaxPly)) {
        value += ply;
    }

    unpackTTMove(metaA, ttMove);

    const uint32_t flag = (metaA >> TTStore::TT_FLAG_SHIFT) & 0x3u;
    if (flag == TT_EXACT) {
        // 精确值可直接返回，不需要继续展开子树。
        return true;
    }
    if (flag == TT_LOWER) {
        // 该节点真实值 >= entry.value，因此 alpha 可以直接抬高。
        alpha = std::max(alpha, value);
    }
    else {
        // 该节点真实值 <= entry.value，因此 beta 可以直接压低。
        beta = std::min(beta, value);
    }

    // 窗口被收紧到 alpha >= beta 时，说明这个节点已经足够让当前搜索剪枝。
    return alpha >= beta;
}

void NineChess_AI_AB::storeTransposition(SearchContext& ctx, uint64_t hash, int depth, int value,
    int alpha, int beta, const Move& bestMove, int ply) const
{
    TTStore& store = *m_tt;
    TTStore::Shard& shard = store.shards[hash & (TTStore::SHARD_COUNT - 1u)];
    TTStore::TTBucket& bucket =
        shard.buckets[(hash >> 8) & (TTStore::BUCKET_COUNT - 1u)];
    std::lock_guard<std::mutex> lock(shard.mutex);

    ++ctx.stats.ttStores;

    // 胜负分入库前换算成“距本节点的相对距离”（+ply）：
    // evaluateTerminal 产生的 WIN_SCORE-ply 编码的是“距搜索根的绝对步数”，
    // 直接入库会让不同 ply 命中同一局面时读出错误的取胜/失败距离。
    // 换算后取值域 (WIN_SCORE-kMaxPly, WIN_SCORE+128) ⊂ int16，打包安全。
    if (value > WIN_SCORE - kMaxPly) {
        value += ply;
    }
    else if (value < -(WIN_SCORE - kMaxPly)) {
        value -= ply;
    }

    // 打包新条目（位布局见 TTStore 注释）：
    // 若 bestValue 没有跳出原窗口，则它是精确值；
    // 若 bestValue <= alpha，说明这是一个"最多就这么好"的上界；
    // 若 bestValue >= beta，说明这是一个"至少这么好"的下界。
    uint32_t metaA = static_cast<uint32_t>(
        static_cast<uint16_t>(clampScore(value, -INF_SCORE, INF_SCORE)));
    uint32_t flag = TT_EXACT;
    if (value <= alpha) {
        flag = TT_UPPER;
    }
    else if (value >= beta) {
        flag = TT_LOWER;
    }
    metaA |= flag << TTStore::TT_FLAG_SHIFT;

    if (bestMove.type != MOVE_NONE) {
        metaA |= static_cast<uint32_t>(bestMove.type) << TTStore::TT_TYPE_SHIFT;
        if (bestMove.from >= 0) {
            metaA |= (static_cast<uint32_t>(bestMove.from) + 1u) << TTStore::TT_FROM_SHIFT;
        }
        if (bestMove.to >= 0) {
            metaA |= (static_cast<uint32_t>(bestMove.to) + 1u) << TTStore::TT_TO_SHIFT;
        }
    }

    const uint32_t packedDepth = static_cast<uint32_t>(depth) & 0xffu;
    const uint32_t metaB = packedDepth
        | ((m_generation & 0xffffu) << TTStore::TT_GEN_SHIFT);

    // 写入策略：
    // 1. 桶内已有同键槽位：维持"深度大的覆盖，浅的只刷新代数"；
    // 2. 否则优先占用空槽；两槽都非空且都非本键时，淘汰两槽中"较劣"者
    //    （更老世代优先，其次更浅深度）。
    const uint32_t currentGeneration = m_generation & 0xffffu;
    const auto slotWorseThan = [currentGeneration](
        const TTStore::TTSlot& lhs, const TTStore::TTSlot& rhs) {
        const uint32_t genL = (lhs.metaB & TTStore::TT_GEN_MASK) >> TTStore::TT_GEN_SHIFT;
        const uint32_t genR = (rhs.metaB & TTStore::TT_GEN_MASK) >> TTStore::TT_GEN_SHIFT;
        if (genL != genR) {
            // 世代按"环回后更老"处理：与当前世代差距大者更劣。
            const uint32_t ageL = currentGeneration - genL;
            const uint32_t ageR = currentGeneration - genR;
            return ageL > ageR;
        }
        return (lhs.metaB & 0xffu) < (rhs.metaB & 0xffu);
    };

    TTStore::TTSlot* victim = nullptr;
    for (TTStore::TTSlot& slot : bucket.slotArray) {
        if (slot.key == hash) {
            if ((slot.metaB & 0xffu) <= packedDepth) {
                slot.metaA = metaA;
                slot.metaB = metaB;
            }
            else {
                // 已有条目比当前更深时仍然保留旧值，但刷新代数，
                // 表示它在当前真实局面的搜索中仍然是活跃的。
                slot.metaB = (slot.metaB & ~TTStore::TT_GEN_MASK)
                    | (currentGeneration << TTStore::TT_GEN_SHIFT);
            }
            return;
        }
        if (slot.key == 0u) {
            slot.key = hash;
            slot.metaA = metaA;
            slot.metaB = metaB;
            return;
        }
        if (victim == nullptr || slotWorseThan(slot, *victim)) {
            victim = &slot;
        }
    }
    victim->key = hash;
    victim->metaA = metaA;
    victim->metaB = metaB;
}

void NineChess_AI_AB::beginTranspositionGeneration()
{
    TTStore& store = *m_tt;
    std::lock_guard<std::mutex> lock(store.metaMutex);
    ++store.generation;
    if (store.generation == 0u) {
        ++store.generation;
    }
    m_generation = store.generation;
}

uint64_t NineChess_AI_AB::makeSearchHash(SearchContext& ctx) const
{
    // 出口统一做一次 mix64 雪崩：
    // lite 哈希的 48 位是按点位排列的稠密位展开（未混合），
    // 若直接用低位做分片/桶索引，结构相近的局面会挤进同一槽位互相覆盖。
    // 雪崩后任意位段都均匀，索引才能正确分散。
    uint64_t hash = 0;
    switch (m_options.hashMode)
    {
    case HashMode::Plain:
        hash = makePlainHash(ctx);
        break;
    case HashMode::OpeningCanonical:
        // 开局是唯一对称收益明显高于成本的阶段；
        // 进入中局后对称破缺，回退普通哈希换取 NPS。
        if (ctx.board.getPhase() == GAME_OPENING) {
            hash = makeCanonicalHash(ctx);
        }
        else {
            hash = makePlainHash(ctx);
        }
        break;
    case HashMode::FullCanonical:
    default:
        hash = makeCanonicalHash(ctx);
        break;
    }
    return mix64(hash);
}

uint64_t NineChess_AI_AB::makePlainHash(SearchContext& ctx) const
{
    // 与 canonical 视角完全一致的普通哈希：
    // 编号规则用 hard（含编号层与历史三连），普通规则用 lite。
    // 编号规则的层项/历史项来自增量累加器（applyMove 差量更新、undoMove 快照恢复），
    // 与全量重算逐位一致；lite 部分（status + 主位棋盘）本就只有十几次位运算，每次重算。
    uint64_t hash = 0;
    if (ctx.board.m_rule.allowRepeatedMills) {
        hash = ctx.board.m_data.getHashLite();
    }
    else {
        hash = hardHashCombine(ctx.board.m_data.getHashLite(),
            ctx.hardLayerAccum, ctx.hardHistoryAccum,
            ctx.board.m_data.millHistory.size());
    }

    int32_t selectedPos = -1;
    if (ctx.board.getPhase() == GAME_MID
        && ctx.board.getAction() == ACTION_PLACE
        && ctx.board.isValidPos(ctx.board.m_selectedPos)) {
        // 处于“已选中棋子，等待落点”的状态时，selectedPos 实际上是局面的一部分。
        selectedPos = ctx.board.m_selectedPos;
    }
    return mixSelectedPos(hash, selectedPos);
}

void NineChess_AI_AB::resetHardHashAccum(SearchContext& ctx) const
{
    // 局面被整体替换（= m_root）后全量重建累加器；
    // 平时由 applyMove/undoMove 差量维护，这里只在搜索边界调用。
    ctx.hardLayerAccum = 0;
    ctx.hardHistoryAccum = 0;
    if (ctx.board.m_rule.allowRepeatedMills) {
        return; // lite 规则不使用累加器
    }

    const NineChess::ChessData& data = ctx.board.m_data;
    for (uint32_t i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
        ctx.hardLayerAccum ^= hardHashLayerTerm(data.numberBoards[i],
            data.player1Board, data.player2Board, i);
    }
    // 历史三连查表与增量累加器同一口径全量重建：
    // 局面整体替换后 millHistory 内容随之变化，applyMove/undoMove 的
    // 差量维护不再连续，必须在这里清零重填。
    ctx.millKeySeen.fill(0);
    for (const NineChess::MillKey key : data.millHistory) {
        ++ctx.millKeySeen[key];
        ctx.hardHistoryAccum ^= hardHashHistoryTerm(key);
    }
}

bool NineChess_AI_AB::verifyHardHashAccum(SearchContext& ctx) const
{
    const NineChess::ChessData& data = ctx.board.m_data;
    uint64_t layerAccum = 0;
    for (uint32_t i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
        layerAccum ^= hardHashLayerTerm(data.numberBoards[i],
            data.player1Board, data.player2Board, i);
    }
    if (layerAccum != ctx.hardLayerAccum) {
        return false;
    }

    uint64_t historyAccum = 0;
    for (const NineChess::MillKey key : data.millHistory) {
        historyAccum ^= hardHashHistoryTerm(key);
    }
    return historyAccum == ctx.hardHistoryAccum;
}

uint64_t NineChess_AI_AB::makeCanonicalHash(SearchContext& ctx) const
{
    // 对每个等价变换都生成一个哈希，取最小值作为 canonical key。
    // 这样无论局面是原图、镜像图还是旋转后的图，都会落到同一个 TT 桶里。
    uint64_t bestHash = makeSymmetryHash(ctx, m_symmetry.variant(0));
    for (size_t i = 1; i < m_symmetry.count(); ++i) {
        const uint64_t current = makeSymmetryHash(ctx, m_symmetry.variant(i));
        if (current < bestHash) {
            bestHash = current;
        }
    }
    return bestHash;
}

uint64_t NineChess_AI_AB::makeSymmetryHash(SearchContext& ctx, const SymmetryVariant& symmetry) const
{
    // 先取共享工具算好的“某视角下的局面哈希”（不含 selectedPos），
    // 再把 selectedPos 按同一视角映射后混入。
    uint64_t hash = m_symmetry.viewHash(ctx.board, symmetry);

    int32_t selectedPos = -1;
    if (ctx.board.getPhase() == GAME_MID
        && ctx.board.getAction() == ACTION_PLACE
        && ctx.board.isValidPos(ctx.board.m_selectedPos)) {
        // 处于“已选中棋子，等待落点”的状态时，selectedPos 实际上是局面的一部分。
        selectedPos = symmetry.posMap[static_cast<size_t>(ctx.board.m_selectedPos)];
    }

    return mixSelectedPos(hash, selectedPos);
}

uint64_t NineChess_AI_AB::mixSelectedPos(uint64_t hash, int32_t selectedPos) const
{
    if (selectedPos < 0) {
        return hash;
    }
    return mix64(hash ^ (0x9e3779b97f4a7c15ULL + static_cast<uint64_t>(selectedPos + 1)));
}


void NineChess_AI_AB::countMillsBothSides(SearchContext& ctx, uint32_t occupied,
    MillScan& outP1, MillScan& outP2, bool collectExtras) const
{
    // 单遍扫描全部连线，同时统计双方的可提三连、活二、成三点与
    // 处于三连中的棋子掩码（旧实现每方各扫一遍全部连线，中局估值
    // 热路径上约一半的线扫描开销是重复劳动）。
    // 每条线 3 个点：一方 3 子时另一方必然 0 子、一方活二（2 子 + 唯一
    // 空位）时另一方在该线也必然无活二，因此双方条件可独立判定，
    // 数值与旧的“按玩家分遍扫描”逐位一致。
    // 编号规则：历史中已登记过的同编号三连不能再提子，不计入可提三连，
    // 但其棋子仍处于三连中（不可被提），照常计入 inMillMask。
    const uint32_t board1 = ctx.board.boardOf(PLAYER1) & ctx.board.m_validBoardMask;
    const uint32_t board2 = ctx.board.boardOf(PLAYER2) & ctx.board.m_validBoardMask;
    int claimable1 = 0;
    int claimable2 = 0;
    int open1 = 0;
    int open2 = 0;
    uint32_t threat1 = 0;
    uint32_t threat2 = 0;
    uint32_t inMill1 = 0;
    uint32_t inMill2 = 0;
    const bool repeatedMills = ctx.board.m_rule.allowRepeatedMills;
    // 该规则下"可提三连"列是否为活项：规则 2 表行置 0（编号登记后站立三连永不再提），
    // 此时连历史登记查表也可以省掉（每叶子每条线一次查表）。
    const bool needClaimable = m_weights.openingMill != 0 || m_weights.midMill != 0;
    for (uint32_t lineId = 0; lineId < ctx.board.m_lineCount; ++lineId) {
        const uint32_t mask = ctx.board.m_lineMasks[lineId];
        const uint32_t bits1 = board1 & mask;
        const uint32_t bits2 = board2 & mask;
        const uint32_t occBits = occupied & mask;
        if (bits1 == mask) {
            if (collectExtras) {
                inMill1 |= mask;
            }
            if (needClaimable && (repeatedMills || !isMillKeyInHistory(ctx, PLAYER1, lineId))) {
                ++claimable1;
            }
        }
        else if (POPCOUNT32(bits1) == 2u && occBits == bits1) {
            // 该活二的成三点（线内唯一空位）；多个活二的成三点互不相同才是真威胁，
            // 共点的双活二会被对手一手全堵死。
            ++open1;
            if (collectExtras) {
                threat1 |= mask & ~occupied;
            }
        }
        if (bits2 == mask) {
            if (collectExtras) {
                inMill2 |= mask;
            }
            if (needClaimable && (repeatedMills || !isMillKeyInHistory(ctx, PLAYER2, lineId))) {
                ++claimable2;
            }
        }
        else if (POPCOUNT32(bits2) == 2u && occBits == bits2) {
            ++open2;
            if (collectExtras) {
                threat2 |= mask & ~occupied;
            }
        }
    }
    outP1.claimable = claimable1;
    outP1.openMills = open1;
    outP1.forkPoints = static_cast<int>(POPCOUNT32(threat1));
    outP1.inMillMask = inMill1;
    outP2.claimable = claimable2;
    outP2.openMills = open2;
    outP2.forkPoints = static_cast<int>(POPCOUNT32(threat2));
    outP2.inMillMask = inMill2;
}

bool NineChess_AI_AB::isMillKeyInHistory(SearchContext& ctx, NineChess::Players player,
    uint32_t lineId) const
{
    if (ctx.board.m_data.millHistory.empty()) {
        return false;
    }
    const NineChess::MillKey key = ctx.board.makeMillKeyForLine(player, lineId);
    // SearchContext 维护的 O(1) 查表替代 board.hasMillKey 的线性扫描；
    // 表内容与 ctx.board.m_data.millHistory 严格同步
    // （applyMove ++ / undoMove -- / resetHardHashAccum 全量重建）。
    return ctx.millKeySeen[key] != 0;
}

bool NineChess_AI_AB::isHypotheticalMillInHistory(SearchContext& ctx, NineChess::Players player,
    uint32_t lineId, int32_t fromPos, int32_t toPos) const
{
    int32_t numbers[MILL] = { -1, -1, -1 };
    for (int32_t i = 0; i < MILL; ++i) {
        const int32_t pos = ctx.board.m_linePos[lineId][i];
        if (pos == toPos) {
            // 假设性落子位置：走子时继承来源子的编号，开局时取下一颗新子编号。
            numbers[i] = fromPos >= 0
                ? ctx.board.getPieceNumberAtPos(fromPos)
                : nextPlacementNumber(ctx, player);
        }
        else {
            numbers[i] = ctx.board.getPieceNumberAtPos(pos);
        }
        if (numbers[i] < 0) {
            // 无法确定编号时保守视为可提，避免排序误伤。
            return false;
        }
    }

    const NineChess::MillKey key = makeMillKey(player == PLAYER2, lineId,
        static_cast<uint32_t>(numbers[0]),
        static_cast<uint32_t>(numbers[1]),
        static_cast<uint32_t>(numbers[2]));
    return ctx.millKeySeen[key] != 0;
}

int32_t NineChess_AI_AB::nextPlacementNumber(SearchContext& ctx, NineChess::Players player) const
{
    const uint32_t inHand = player == PLAYER1
        ? ctx.board.getPlayer1InHand()
        : ctx.board.getPlayer2InHand();
    return static_cast<int32_t>(ctx.board.m_rule.piecesPerSide) - static_cast<int32_t>(inHand);
}

int NineChess_AI_AB::countMobility(SearchContext& ctx, NineChess::Players player,
    uint32_t occupied) const
{
    if (ctx.board.getPhase() != GAME_MID) {
        return 0;
    }

    const uint32_t empty = (~occupied) & ctx.board.m_validBoardMask;

    if (ctx.board.getAction() == ACTION_CAPTURE && ctx.board.getTurn() == player) {
        return static_cast<int>(ctx.board.getPendingCaptures());
    }

    if (ctx.board.getAction() == ACTION_PLACE
        && ctx.board.getTurn() == player
        && ctx.board.isValidPos(ctx.board.m_selectedPos)) {
        if (ctx.board.canFly(player)) {
            return static_cast<int>(POPCOUNT32(empty));
        }
        return static_cast<int>(POPCOUNT32(ctx.board.m_moveMask[ctx.board.m_selectedPos] & empty));
    }

    uint32_t pieces = ctx.board.boardOf(player) & ctx.board.m_validBoardMask;
    int mobility = 0;
    if (ctx.board.canFly(player)) {
        const int emptyCount = static_cast<int>(POPCOUNT32(empty));
        while (pieces != 0u) {
            ++mobility;
            pieces &= pieces - 1u;
        }
        return mobility * emptyCount;
    }

    while (pieces != 0u) {
        const int32_t pos = CTZ32(pieces);
        mobility += static_cast<int>(POPCOUNT32(ctx.board.m_moveMask[pos] & empty));
        pieces &= pieces - 1u;
    }
    return mobility;
}

int NineChess_AI_AB::countLinesThroughPos(SearchContext& ctx, NineChess::Players player, int32_t pos) const
{
    if (!ctx.board.isValidPos(pos)) {
        return 0;
    }

    const uint32_t board = ctx.board.boardOf(player) & ctx.board.m_validBoardMask;
    int score = 0;
    for (uint32_t index = 0; index < ctx.board.m_posLineCount[pos]; ++index) {
        const int32_t lineId = ctx.board.m_posLineIds[pos][index];
        if (lineId < 0) {
            continue;
        }
        score += static_cast<int>(POPCOUNT32(board & ctx.board.m_lineMasks[lineId]));
    }
    return score;
}

int NineChess_AI_AB::countClaimableMillsAfterOccupy(SearchContext& ctx, NineChess::Players player,
    int32_t fromPos, int32_t toPos) const
{
    uint32_t board = ctx.board.boardOf(player) & ctx.board.m_validBoardMask;
    if (fromPos >= 0) {
        board &= ~NineChess::bitOf(fromPos);
    }
    board |= NineChess::bitOf(toPos);

    int count = 0;
    for (uint32_t index = 0; index < ctx.board.m_posLineCount[toPos]; ++index) {
        const int32_t lineId = ctx.board.m_posLineIds[toPos][index];
        if (lineId < 0 || (board & ctx.board.m_lineMasks[lineId]) != ctx.board.m_lineMasks[lineId]) {
            continue;
        }
        // 编号规则：历史中已登记过的同编号三连不能再提子，不计入。
        if (!ctx.board.m_rule.allowRepeatedMills
            && isHypotheticalMillInHistory(ctx, player, static_cast<uint32_t>(lineId), fromPos, toPos)) {
            continue;
        }
        ++count;
    }
    return count;
}

// 返回值：board 中每个在盘点位的结构价值之和（单方口径，非双方差值）。
// 每点价值 = 该点穿过的连线数（m_pointValue 在 setChess 时按 m_posLineCount 填表）。
// evaluate() 对双方各调一次、相减得到差值，再乘 pointValueWeight 计入总分；
// pointValueWeight 为 0（点位价值关闭）时直接返回 0，跳过逐点求和。
int NineChess_AI_AB::countPointValue(SearchContext& ctx, uint32_t board) const
{
    if (m_options.pointValueWeight == 0) {
        return 0;
    }
    board &= ctx.board.m_validBoardMask;
    // 按字节查表代替 CTZ 逐位累加（m_pointValue 只与 bit % 8 有关，三个字节段共用一表）。
    return static_cast<int>(m_pointValueByteLut[board & 255u])
        + static_cast<int>(m_pointValueByteLut[(board >> 8) & 255u])
        + static_cast<int>(m_pointValueByteLut[board >> 16]);
}

bool NineChess_AI_AB::isSameMove(const Move& lhs, const Move& rhs) const
{
    return lhs.type == rhs.type && lhs.from == rhs.from && lhs.to == rhs.to;
}

std::string NineChess_AI_AB::formatMove(const Move& move) const
{
    if (move.type == MOVE_CAPTURE) {
        return m_root.formatCaptureCommand(move.to);
    }
    if (move.type == MOVE_SHIFT) {
        return m_root.formatMoveCommand(move.from, move.to);
    }
    if (move.type == MOVE_PLACE) {
        return m_root.formatPointCommand(move.to);
    }
    return "error!";
}
