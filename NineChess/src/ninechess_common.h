/****************************************************************************
** NineChess - 九连棋游戏
** 作者: liuweilhy (liuweilhy@163.com)
** 日期: 2013.01.14
**
** 九连棋游戏的公共基础定义
** 包含：
**   - 棋盘与规则相关常量
**   - 紧凑 status 的位布局定义
**   - 规则参数结构体 Rule
**   - AI / 核心逻辑共用的棋局结构体 ChessData
****************************************************************************/

#pragma once

#include <array>
#include <cstdint>
#include <vector>

// 位操作的兼容性处理
#if __cplusplus >= 202002L
#include <bit>
#define POPCOUNT32(x) static_cast<uint32_t>(std::popcount(x))
#define POPCOUNT64(x) static_cast<uint64_t>(std::popcount(x))
#define CTZ32(x) std::countr_zero(x)
#define CTZ64(x) std::countr_zero(x)
#elif defined(__GNUC__) || defined(__clang__)
#define POPCOUNT32(x) __builtin_popcount(x)
#define POPCOUNT64(x) __builtin_popcountll(x)
#define CTZ32(x) __builtin_ctz(x)
#define CTZ64(x) __builtin_ctzll(x)
#elif defined(_MSC_VER)
#include <intrin.h>
#define POPCOUNT32(x) __popcnt(x)
#define POPCOUNT64(x) __popcnt64(x)
#define CTZ32(x) _tzcnt_u32(x)
#define CTZ64(x) _tzcnt_u64(x)
#else
#error "No popcount/ctz implementation"
#endif

// ================== 基础常量 ==================
// 三连固定为 3，同时也是大多数规则的赛点子数。
constexpr int MILL = 3;
// 棋盘一共有 3 圈：内圈、中圈、外圈。
constexpr int RING = 3;
// 每圈固定 8 个落子点。
constexpr int SEAT = 8;
// 棋盘总点位数：3 * 8 = 24。
constexpr int BOARD_SIZE = RING * SEAT;
// 项目当前内置 4 套规则。
constexpr int RULE_COUNT = 4;
// 任一规则单方最大棋子数。打三棋为 12，其余规则为 9。
constexpr int MAX_PIECES_PER_SIDE = 12;
// 序号位棋盘只服务于带编号的九连棋规则，因此最多只需要 9 层。
constexpr int NUMBERED_PIECE_COUNT = 9;

// ==================== 规则结构体 ====================
// Rule 描述一套完整规则。
// 统一使用语义化的新字段名，避免继续混用历史命名。
struct Rule {
    // 规则名称，例如“成三棋”“莫里斯九子棋”。
    const char* name = nullptr;

    // 规则说明文本。
    const char* description = nullptr;

    // 每方棋子数。当前规则只会是 9 或 12。
    uint32_t piecesPerSide = 0;

    // 判负所需的最低存活子数。通常为 3。
    uint32_t minPiecesToSurvive = 0;

    // 棋盘是否存在对角连线。打三棋有斜线，其余规则没有。
    bool hasDiagonalLines = false;

    // 摆棋阶段被提子的点位，是否在开局结束前都视为禁点。
    bool hasForbiddenPoints = false;

    // 摆子完成后，是否由后摆棋的一方先走。
    bool defenderMovesFirst = false;

    // 同位置、同序号的三连是否允许重复提子。
    bool allowRepeatedMills = false;

    // 一步同时形成多个三连时，是否允许多提子。
    bool allowMultiCapture = false;

    // 摆满棋盘时是否判先手负；若为 false，则判和。
    bool fullBoardIsLoss = false;

    // 中局无路可走时是否判负；若为 false，则视为轮空，由对手继续走。
    bool blockedIsLoss = false;

    // 剩三子时是否允许飞子到任意空位。
    bool allowFlying = false;

};

// ==================== status 位布局 ====================
// status 的设计目标是：
// 1. 让高频状态集中存储，便于压缩、复制和哈希；
// 2. 让“后手手牌数”位于最低 4 位，以支持直接 --status；
// 3. 让“待去子数 / 阶段 / 动作 / 当前轮次”都能被快速读取。
//
// 当前位布局：
// bit  0-3  : 后手手牌数（0~12）
// bit  4-5  : 待去子数（0~3）
// bit  6-8  : 局面阶段
// bit  9-11 : 当前动作
// bit 12-13 : 当前轮次
//
// 目前总共使用 14 bit，仍保留后续扩展空间。
constexpr uint32_t STATUS_PLAYER2_IN_HAND_SHIFT = 0;
constexpr uint32_t STATUS_PLAYER2_IN_HAND_MASK = 0x0000000f;
constexpr uint32_t STATUS_PENDING_CAPTURES_SHIFT = 4;
constexpr uint32_t STATUS_PENDING_CAPTURES_MASK = 0x00000030;
constexpr uint32_t STATUS_PHASE_SHIFT = 6;
constexpr uint32_t STATUS_PHASE_MASK = 0x000001c0;
constexpr uint32_t STATUS_ACTION_SHIFT = 9;
constexpr uint32_t STATUS_ACTION_MASK = 0x00000e00;
constexpr uint32_t STATUS_TURN_SHIFT = 12;
constexpr uint32_t STATUS_TURN_MASK = 0x00003000;

enum Phases : uint32_t {
    GAME_NOTSTARTED = 0x00000000,
    GAME_OPENING = 0x00000040,
    GAME_MID = 0x00000080,
    GAME_OVER = 0x00000100
};

enum Actions : uint32_t {
    ACTION_NONE = 0x00000000,
    ACTION_CHOOSE = 0x00000200,
    ACTION_PLACE = 0x00000400,
    ACTION_CAPTURE = 0x00000800
};

enum Players : uint32_t {
    NOBODY = 0x00000000,
    PLAYER1 = 0x00001000,
    PLAYER2 = 0x00002000,
    // DRAW 不再作为 status 的常规状态位使用；
    // 表示禁止点或平局。
    DRAW = PLAYER1 | PLAYER2
};

// 旋转角度定义，仅用于图形变换。
enum Rotates : uint32_t {
    ROTATE_0 = 0x00000000,
    ROTATE_LEFT = 0x00000001,
    ROTATE_RIGHT = 0x00000002,
    ROTATE_180 = 0x00000004
};

// ==================== 九连棋三连记录位布局 ====================
// 九连棋不只关心“三个点位形成了三连”，还关心：
// 1. 这是哪一方形成的；
// 2. 这是哪一条合法三连线；
// 3. 这条线 3 个固定位置上分别站的是哪 3 颗序号棋。
//
// 这里不直接存 3 个棋盘位置，而是存 lineId。
// 原因是：三连一定落在预定义的合法连线上；一旦 lineId 固定，
// “位置”就由该 lineId 的 3 个固定点位唯一确定。
//
// 采用 lineId 后，一条三连记录只需要：
// bit  0-2  : 该线第 0 个固定位置上的棋子序号（0~8）
// bit  3-5  : 该线第 1 个固定位置上的棋子序号（0~8）
// bit  6-8  : 该线第 2 个固定位置上的棋子序号（0~8）
// bit  9-12 : 三连线编号 lineId（0~15，九连棋足够）
// bit 13    : 玩家位，0 表示先手，1 表示后手
// bit 14-15 : 预留
//
// 这样一条记录只占 14 bit，完整装进 uint16_t。
using MillKey = uint16_t;
constexpr MillKey MILL_KEY_NONE = 0x0000u;
constexpr uint32_t MILL_KEY_PIECE0_SHIFT = 0;
constexpr uint32_t MILL_KEY_PIECE1_SHIFT = 3;
constexpr uint32_t MILL_KEY_PIECE2_SHIFT = 6;
constexpr uint32_t MILL_KEY_LINE_SHIFT = 9;
constexpr uint32_t MILL_KEY_PLAYER_SHIFT = 13;
constexpr MillKey MILL_KEY_PIECE_MASK = 0x0007u;
constexpr MillKey MILL_KEY_PIECE0_MASK = 0x0007u;
constexpr MillKey MILL_KEY_PIECE1_MASK = 0x0038u;
constexpr MillKey MILL_KEY_PIECE2_MASK = 0x01c0u;
constexpr MillKey MILL_KEY_LINE_MASK = 0x1e00u;
constexpr MillKey MILL_KEY_PLAYER_MASK = 0x2000u;
constexpr MillKey MILL_KEY_USED_MASK = 0x3fffu;

// 生成一条紧凑 MillKey。
// 注意：
// 1. 3 个序号必须按该 lineId 预定义的 3 个位置顺序传入；
// 2. 因为“相同位置且相同顺序的三连”才被视为同一历史记录，所以顺序本身是状态的一部分；
// 3. 序号从 0 开始，因此每颗棋只需 3 bit。
inline MillKey makeMillKey(bool isPlayer2, uint32_t lineId,
    uint32_t piece0, uint32_t piece1, uint32_t piece2)
{
    return static_cast<MillKey>(
          ((piece0 & MILL_KEY_PIECE_MASK) << MILL_KEY_PIECE0_SHIFT)
        | ((piece1 & MILL_KEY_PIECE_MASK) << MILL_KEY_PIECE1_SHIFT)
        | ((piece2 & MILL_KEY_PIECE_MASK) << MILL_KEY_PIECE2_SHIFT)
        | ((lineId & 0x000fu) << MILL_KEY_LINE_SHIFT)
        | ((static_cast<uint32_t>(isPlayer2) & 0x0001u) << MILL_KEY_PLAYER_SHIFT));
}

// 读取 MillKey 中第 0 个固定位置上的棋子序号。
inline uint32_t getMillKeyPiece0(MillKey key)
{
    return (key & MILL_KEY_PIECE0_MASK) >> MILL_KEY_PIECE0_SHIFT;
}

// 读取 MillKey 中第 1 个固定位置上的棋子序号。
inline uint32_t getMillKeyPiece1(MillKey key)
{
    return (key & MILL_KEY_PIECE1_MASK) >> MILL_KEY_PIECE1_SHIFT;
}

// 读取 MillKey 中第 2 个固定位置上的棋子序号。
inline uint32_t getMillKeyPiece2(MillKey key)
{
    return (key & MILL_KEY_PIECE2_MASK) >> MILL_KEY_PIECE2_SHIFT;
}

// 读取 MillKey 对应的三连线编号。
inline uint32_t getMillKeyLineId(MillKey key)
{
    return (key & MILL_KEY_LINE_MASK) >> MILL_KEY_LINE_SHIFT;
}

// 判断该 MillKey 是否属于后手。
// 这里返回 bool，而不是 Players：
// Players 枚举是 status 专用的预移位位段值，不适合复用到 MillKey。
inline bool isMillKeyPlayer2(MillKey key)
{
    return (key & MILL_KEY_PLAYER_MASK) != 0;
}

// ==================== hard 哈希组件函数（前置声明） ====================
// getHashHard() 与 AI 的增量哈希共用这三个组件，保证
// "全量重算"与"增量累加"两条路径逐位一致。定义在 ChessData 之后
// （需要引用 ChessData::VALID_BOARD_MASK）。
inline uint64_t hashLiteBoards(uint32_t status, uint32_t player1Board,
    uint32_t player2Board, uint32_t forbiddenBoard);
inline uint64_t hardHashLayerTerm(uint32_t layerBits, uint32_t player1Board,
    uint32_t player2Board, uint32_t layerIndex);
inline uint64_t hardHashHistoryTerm(uint16_t millKey);
inline uint64_t hardHashCombine(uint64_t liteHash, uint64_t layerAccum,
    uint64_t historyAccum, size_t historySize);

// ==================== 棋局数据结构 ====================
// ChessData 是 NineChess 核心逻辑和 AI 共用的局面描述。
//
// 其中：
// 1. status 用于打包最常访问的小状态，便于压缩和哈希；
// 2. 主位棋盘负责描述“谁占了哪个点”；
// 3. 序号位棋盘负责描述“该点上的棋是几号棋”；
// 4. millHistory 负责记录九连棋中已经出现过的历史三连。
struct ChessData {
    // 只允许使用低 24 位。所有位棋盘读写和哈希都应先套这个 mask。
    static constexpr uint32_t VALID_BOARD_MASK = 0x00ffffffu;

    // 只有这些位段参与常规局面哈希。
    // 高位若以后扩展临时标记，不会污染当前置换表键值。
    static constexpr uint32_t HASH_STATUS_MASK =
        STATUS_PLAYER2_IN_HAND_MASK |
        STATUS_PENDING_CAPTURES_MASK |
        STATUS_PHASE_MASK |
        STATUS_ACTION_MASK |
        STATUS_TURN_MASK;

    // phase / action / turn 三个位段经常一起读取或整体覆盖，
    // 单独提成一个组合掩码后：
    // 1. 语义更清楚；
    // 2. 避免在多个函数里重复书写同一长串按位或表达式；
    // 3. 这本身也是编译期常量，不会产生额外运行时开销。
    static constexpr uint32_t STATE_MASK =
        STATUS_PHASE_MASK |
        STATUS_ACTION_MASK |
        STATUS_TURN_MASK;

    // 先手手牌数比后手少 1 的两种开局子状态。
    // 这里直接保存为预先拼好的完整状态常量，便于热路径中一次比较完成判断。
    static constexpr uint32_t PLAYER1_PLACED_ONE_MORE_STATE_1 =
        GAME_OPENING | ACTION_PLACE | PLAYER2;
    static constexpr uint32_t PLAYER1_PLACED_ONE_MORE_STATE_2 =
        GAME_OPENING | ACTION_CAPTURE | PLAYER1;

    // 默认构造时把所有核心状态清零。
    // 这样 AI 在批量创建节点时，不会拿到未初始化的脏位棋盘。
    ChessData()
        : status(0),
          player1Board(0),
          player2Board(0),
          forbiddenBoard(0),
          numberBoards{},
          millHistory()
    {
    }

    // 显式拷贝构造：保证 numberBoards 和 millHistory 被完整复制。
    ChessData(const ChessData& other)
        : status(other.status),
          player1Board(other.player1Board),
          player2Board(other.player2Board),
          forbiddenBoard(other.forbiddenBoard),
          numberBoards{},
          millHistory(other.millHistory)
    {
        for (int i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
            numberBoards[i] = other.numberBoards[i];
        }
    }

    // 显式赋值：和拷贝构造保持一致，避免以后追加成员时漏拷贝。
    ChessData& operator=(const ChessData& other)
    {
        if (this == &other)
            return *this;

        status = other.status;
        player1Board = other.player1Board;
        player2Board = other.player2Board;
        forbiddenBoard = other.forbiddenBoard;
        for (int i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
            numberBoards[i] = other.numberBoards[i];
        }
        millHistory = other.millHistory;
        return *this;
    }

    // 打包状态字段。详见上方 status 位布局说明。
    uint32_t status = 0;

    // ==================== status 访问接口 ====================
    // 这些函数全部围绕 status 工作。
    // 设计原则：
    // 1. status 是相关小状态的唯一真值；
    // 2. get 函数只做掩码/移位；
    // 3. set 函数只覆盖对应位段，不影响其它状态位。

    inline uint32_t getPlayer2InHand() const
    {
        return status & STATUS_PLAYER2_IN_HAND_MASK;
    }

    inline uint32_t getPlayer1InHand() const
    {
        const uint32_t player2InHand = getPlayer2InHand();
        // 只存后手手牌数时，先手手牌数要靠“当前阶段 + 当前动作 + 当前轮次”推导。
        //
        // 开局阶段只有“刚刚完成落子、但尚未切换轮次”的一方，会比对手少 1 手牌：
        // 1. ACTION_PLACE 且 turn == PLAYER2：
        //    说明先手刚刚落子结束，轮到后手摆子，此时先手少 1；
        // 2. ACTION_CAPTURE 且 turn == PLAYER1：
        //    说明先手刚刚成三并正处于提子流程，此时先手也少 1。
        //
        // 其余情况两边手牌数相同。
        //
        // 这里直接从 status 中一次性取出 phase/action/turn 三个位段再做精确比较，
        // 避免多次调用 getter。由于这 3 组枚举值本身就是预移位后的互斥位段值，
        // 因此可以直接按位拼成一个完整状态常量进行比较。
        const uint32_t state = status & STATE_MASK;
        const bool player1PlacedOneMore =
            state == PLAYER1_PLACED_ONE_MORE_STATE_1
            || state == PLAYER1_PLACED_ONE_MORE_STATE_2;

        return player1PlacedOneMore
            ? (player2InHand > 0u ? (player2InHand - 1u) : 0u)
            : player2InHand;
    }

    inline void setPlayer2InHand(uint32_t inHand)
    {
        status = (status & ~STATUS_PLAYER2_IN_HAND_MASK)
            | ((inHand << STATUS_PLAYER2_IN_HAND_SHIFT) & STATUS_PLAYER2_IN_HAND_MASK);
    }

    inline void decPlayer2InHand()
    {
        // 因为后手手牌数就在最低 4 位，所以合法状态下可以直接 --status。
        // 调用方需要自己保证当前值大于 0，避免借位污染高位状态。
        --status;
    }

    inline void incPlayer2InHand()
    {
        ++status;
    }

    inline uint32_t getPendingCaptures() const
    {
        return (status & STATUS_PENDING_CAPTURES_MASK) >> STATUS_PENDING_CAPTURES_SHIFT;
    }

    inline void setPendingCaptures(uint32_t pendingCaptures)
    {
        status = (status & ~STATUS_PENDING_CAPTURES_MASK)
            | ((pendingCaptures << STATUS_PENDING_CAPTURES_SHIFT) & STATUS_PENDING_CAPTURES_MASK);
    }

    inline void clearPendingCaptures()
    {
        status &= ~STATUS_PENDING_CAPTURES_MASK;
    }

    inline Phases getPhase() const
    {
        return static_cast<Phases>(status & STATUS_PHASE_MASK);
    }

    inline void setPhase(Phases phase)
    {
        status = (status & ~STATUS_PHASE_MASK) | static_cast<uint32_t>(phase);
    }

    inline Actions getAction() const
    {
        return static_cast<Actions>(status & STATUS_ACTION_MASK);
    }

    inline void setAction(Actions action)
    {
        status = (status & ~STATUS_ACTION_MASK) | static_cast<uint32_t>(action);
    }

    inline Players getTurn() const
    {
        return static_cast<Players>(status & STATUS_TURN_MASK);
    }

    inline void setTurn(Players turn)
    {
        status = (status & ~STATUS_TURN_MASK) | static_cast<uint32_t>(turn);
    }

    inline void setState(Phases phase, Actions action, Players turn)
    {
        status &= ~STATE_MASK;
        status |= static_cast<uint32_t>(phase)
            | static_cast<uint32_t>(action)
            | static_cast<uint32_t>(turn);
    }

    // 三个主位棋盘：
    // player1Board   : 先手所有棋子的位置
    // player2Board   : 后手所有棋子的位置
    // forbiddenBoard : 当前被视为禁点的位置
    uint32_t player1Board = 0;
    uint32_t player2Board = 0;
    uint32_t forbiddenBoard = 0;

    // 序号位棋盘：
    // numberBoards[i] 表示“编号 i 的棋子”在棋盘上的位置层。
    // 同编号的先后手棋子共用同一层位棋盘。
    // 因为每方每个编号最多只有 1 颗棋，所以：
    // 1. numberBoards[i] 最多只有 2 个 1；
    // 2. 并且这 2 个 1 必然分别属于先手和后手；
    // 3. 所以在 hard hash 里，可以把每层进一步压成“先手位置 + 后手位置”两个 5 bit 数。
    //
    // 这组位棋盘只在带编号的九连棋规则中使用，因此固定为 9 层。
    uint32_t numberBoards[NUMBERED_PIECE_COUNT] = {};

    // 九连棋历史三连表。
    // 使用 vector 而不是 list，原因是：
    // 1. AI 搜索会频繁复制局面，vector 拷贝更紧凑；
    // 2. hard hash 会遍历整张表，vector 的缓存局部性更好；
    // 3. 这张表在语义上更接近“历史集合”，主要操作是追加和遍历，而不是中间频繁插删。
    //
    // 这里要求调用方只追加“去重后的历史三连”。
    // 也就是说，同一个 MillKey 最多出现一次。
    std::vector<MillKey> millHistory;

    // 动态状态说明：
    // 1. player2InHand 已经打包进 status 的最低 4 位；
    // 2. player1InHand 可由“当前阶段 + 当前轮次 + player2InHand”直接推导；
    // 3. pendingCaptures 已经打包进 status 的第 4~5 位；
    // 4. 双方盘面存活子数可直接由主位棋盘做 popcount 得到。

    // 返回先手当前在盘存活子数。
    inline uint32_t getPlayer1OnBoardCount() const
    {
        return POPCOUNT32(player1Board & VALID_BOARD_MASK);
    }

    // 返回后手当前在盘存活子数。
    inline uint32_t getPlayer2OnBoardCount() const
    {
        return POPCOUNT32(player2Board & VALID_BOARD_MASK);
    }

    // ==================== 哈希接口 ====================
    // 非九连棋规则下，三个 24 位主位棋盘在同一位置上互斥：
    //   00 -> 空位
    //   01 -> 先手棋
    //   10 -> 后手棋
    //   11 -> 禁点
    // 因而整盘可压缩为 24 个 2-bit“数字”，总计 48 bit。
    //
    // getHashLite():
    //   低 48 位编码三个主位棋盘；
    //   高位拼接 status 中实际参与局面判定的有效位。
    inline uint64_t getHashLite() const
    {
        return hashLiteBoards(status, player1Board, player2Board, forbiddenBoard);
    }

    // 九连棋专用 hard hash。
    //
    // 结构上拆成三部分（组件函数在本结构体定义之后，成员函数体可引用）：
    // 1. getHashLite() 得到的 status + 主位棋盘基哈希；
    // 2. 9 个编号层的"层项"——层项只依赖该层的占用与双方主位棋盘，
    //    因此 AI 侧可以按层增量维护（层不变则项不变）；
    // 3. millHistory 的"历史项"——无序集合语义，每条记录独立成项，
    //    追加/回退都能用 XOR 增量维护；
    // 4. hardHashCombine() 把三者合成最终哈希（含表长）。
    //
    // AI 的增量路径与这里的全量重算共用同一组组件函数，
    // 两者保证逐位一致（AI 侧有节流校验兜底）。
    inline uint64_t getHashHard() const
    {
        uint64_t layerAccum = 0;
        for (uint32_t i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
            layerAccum ^= hardHashLayerTerm(numberBoards[i], player1Board, player2Board, i);
        }

        uint64_t historyAccum = 0;
        for (const MillKey key : millHistory) {
            historyAccum ^= hardHashHistoryTerm(key);
        }

        return hardHashCombine(getHashLite(), layerAccum, historyAccum, millHistory.size());
    }
};

// ==================== hard 哈希组件函数 ====================
// 仅供 getHashHard() 与 AI 增量哈希使用；三者共同定义 hard 哈希的位格式。
// 改动任何一个常量或运算都会使已有置换表/开局库键值失效，需谨慎。

inline uint64_t hashMix64(uint64_t value)
{
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

inline uint64_t hashRotl64(uint64_t value, uint32_t shift)
{
    const uint32_t realShift = shift & 63u;
    return realShift == 0u ? value : ((value << realShift) | (value >> (64u - realShift)));
}

// 8 bit 展开为 16 bit（第 b 位放到第 2*b 位）的查表：
// 与原 getHashLite 的 5 步移位掩码展开逐位一致，24 bit 展开只需 3 次查表。
inline const uint16_t* hashSpread8Table()
{
    static const std::array<uint16_t, 256> table = []() {
        std::array<uint16_t, 256> t{};
        for (uint32_t v = 0; v < 256; ++v) {
            uint16_t out = 0;
            for (uint32_t b = 0; b < 8; ++b) {
                if ((v & (1u << b)) != 0u) {
                    out = static_cast<uint16_t>(out | (1u << (2u * b)));
                }
            }
            t[v] = out;
        }
        return t;
    }();
    return table.data();
}

// 与 ChessData::getHashLite() 完全同一公式的自由函数版：
// 便于对称视角等只持有映射后棋盘的场景直接调用，无需构造临时 ChessData（含 vector）。
inline uint64_t hashLiteBoards(uint32_t status, uint32_t player1Board,
    uint32_t player2Board, uint32_t forbiddenBoard)
{
    const uint32_t validMask = ChessData::VALID_BOARD_MASK;
    const uint32_t p1 = player1Board & validMask;
    const uint32_t p2 = player2Board & validMask;
    const uint32_t forb = forbiddenBoard & validMask;
    const uint16_t* spread = hashSpread8Table();
    const auto expand24 = [spread](uint32_t v) -> uint64_t {
        v &= ChessData::VALID_BOARD_MASK;
        return static_cast<uint64_t>(spread[v & 0xffu])
            | (static_cast<uint64_t>(spread[(v >> 8) & 0xffu]) << 16)
            | (static_cast<uint64_t>(spread[v >> 16]) << 32);
    };
    return (expand24(p1 | forb) | (expand24(p2 | forb) << 1))
        | (static_cast<uint64_t>(status & ChessData::HASH_STATUS_MASK) << 48);
}

// 第 layerIndex 个编号层的混合项：
// 层编码 = 先手该号棋位置 | 后手位置<<5 | 层号<<10（位置 0 表示不在盘上）。
// 混合结果只取决于 (layerIndex, player1Pos, player2Pos)，用预计算表替代每次 2 次 hashMix64 乘法，
// 表内元素由原公式逐格生成，返回值与原实现逐位一致。
inline uint64_t hardHashLayerTerm(uint32_t layerBits, uint32_t player1Board,
    uint32_t player2Board, uint32_t layerIndex)
{
    const uint32_t layer = layerBits & ChessData::VALID_BOARD_MASK;
    const uint32_t player1 = player1Board & ChessData::VALID_BOARD_MASK;
    const uint32_t player2 = player2Board & ChessData::VALID_BOARD_MASK;
    const uint32_t player1Piece = player1 & layer;
    const uint32_t player2Piece = player2 & layer;
    const uint32_t player1Pos = player1Piece == 0u ? 0u : (CTZ32(player1Piece) + 1u);
    const uint32_t player2Pos = player2Piece == 0u ? 0u : (CTZ32(player2Piece) + 1u);

    struct LayerTermTable {
        uint64_t value[NUMBERED_PIECE_COUNT][25][25];
        LayerTermTable()
        {
            for (uint32_t i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
                for (uint32_t p1 = 0; p1 <= 24; ++p1) {
                    for (uint32_t p2 = 0; p2 <= 24; ++p2) {
                        const uint64_t layerCode = static_cast<uint64_t>(p1)
                            | (static_cast<uint64_t>(p2) << 5)
                            | (static_cast<uint64_t>(i) << 10);
                        value[i][p1][p2] = hashRotl64(
                            hashMix64(layerCode + 0x9e3779b97f4a7c15ULL), 5u * i + 1u);
                    }
                }
            }
        }
    };
    static const LayerTermTable table;
    if (layerIndex < NUMBERED_PIECE_COUNT) {
        return table.value[layerIndex][player1Pos][player2Pos];
    }
    const uint64_t layerCode = static_cast<uint64_t>(player1Pos)
        | (static_cast<uint64_t>(player2Pos) << 5)
        | (static_cast<uint64_t>(layerIndex) << 10);
    return hashRotl64(hashMix64(layerCode + 0x9e3779b97f4a7c15ULL), 5u * layerIndex + 1u);
}

// 单条历史三连记录的混合项（按键值旋转，避免不同 key 在低位扎堆）。
inline uint64_t hardHashHistoryTerm(uint16_t millKey)
{
    return hashRotl64(
        hashMix64(static_cast<uint64_t>(millKey & MILL_KEY_USED_MASK) + 0x94d049bb133111ebULL),
        static_cast<uint32_t>(millKey) & 63u);
}

// 合成最终 hard 哈希：基哈希 + 层累加 + 历史累加（含表长种子）。
inline uint64_t hardHashCombine(uint64_t liteHash, uint64_t layerAccum,
    uint64_t historyAccum, size_t historySize)
{
    const uint64_t base = hashMix64(liteHash ^ 0x6a09e667f3bcc909ULL) ^ layerAccum;
    // 历史三连表长只做种子的 hashMix64：预计算小表（超长回退原公式），返回值逐位一致。
    static const std::array<uint64_t, 4096> sizeMix = []() {
        std::array<uint64_t, 4096> m{};
        for (size_t i = 0; i < m.size(); ++i) {
            m[i] = hashMix64(static_cast<uint64_t>(i) + 0xd1b54a32d192ed03ULL);
        }
        return m;
    }();
    const uint64_t sizeSeed = historySize < sizeMix.size()
        ? sizeMix[historySize]
        : hashMix64(static_cast<uint64_t>(historySize) + 0xd1b54a32d192ed03ULL);
    const uint64_t historyHash = sizeSeed ^ historyAccum;
    return hashMix64(base ^ hashRotl64(historyHash, 29u));
}

