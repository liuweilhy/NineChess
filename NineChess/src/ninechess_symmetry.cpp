/****************************************************************************
** NineChess - 对称变换共享工具实现
****************************************************************************/

#include "ninechess_symmetry.h"

#include <memory>

namespace
{
    using HistoryTermTable = std::array<std::array<uint64_t, 16384>, 16>;

    // 历史三连项预计算表：[视角编号][key & MILL_KEY_USED_MASK] -> 映射后历史项的哈希。
    // 约 2MB，必须放堆上（栈上 2MB 局部数组会撑爆 MSVC 默认 1MB 栈）；
    // 静态指针 + release 做进程级单例（C++11 起初始化线程安全，退出时由 OS 回收，无析构顺序问题）。
    const HistoryTermTable& historyTable()
    {
        static const HistoryTermTable* const table = []()
        {
            auto lut = std::make_unique<HistoryTermTable>();
            NineChess tmpChess;
            NineChessSymmetry tmpSym;
            tmpSym.build(tmpChess);
            for (uint32_t s = 0; s < 16; ++s) {
                for (uint32_t k = 0; k < 16384; ++k) {
                    (*lut)[s][k] = hardHashHistoryTerm(tmpSym.mapMillKey(
                        static_cast<NineChess::MillKey>(k), tmpSym.variant(s), tmpChess));
                }
            }
            return lut.release();
        }();
        return *table;
    }
}

void NineChessSymmetry::build(const NineChess& chess)
{
    if (m_built && m_builtLineCount == chess.m_lineCount) {
        return;
    }

    m_count = 0;

    // 当前棋盘的等价变换由三类离散操作组合而成：
    // 1. 左右镜像
    // 2. 内外翻转（交换三层方框）
    // 3. 0 / 左转90 / 180 / 右转90
    // 共 2 * 2 * 4 = 16 种。
    for (int mirror = 0; mirror < 2; ++mirror) {
        for (int turn = 0; turn < 2; ++turn) {
            for (int rotate = 0; rotate < 4; ++rotate) {
                SymmetryVariant& symmetry = m_variants[m_count++];
                symmetry.index = static_cast<uint32_t>(m_count - 1);
                symmetry.lineMap.fill(-1);

                // 先建点位映射：原点位 -> 变换后的点位。
                for (int32_t pos = 0; pos < BOARD_SIZE; ++pos) {
                    int32_t mapped = pos;
                    if (mirror != 0) {
                        mapped = NineChess::transformPos(mapped, NineChess::TRANSFORM_MIRROR);
                    }
                    if (turn != 0) {
                        mapped = NineChess::transformPos(mapped, NineChess::TRANSFORM_TURN);
                    }

                    switch (rotate)
                    {
                    case 1:
                        mapped = NineChess::transformPos(mapped, NineChess::TRANSFORM_ROTATE_LEFT);
                        break;
                    case 2:
                        mapped = NineChess::transformPos(mapped, NineChess::TRANSFORM_ROTATE_180);
                        break;
                    case 3:
                        mapped = NineChess::transformPos(mapped, NineChess::TRANSFORM_ROTATE_RIGHT);
                        break;
                    default:
                        break;
                    }

                    symmetry.posMap[static_cast<size_t>(pos)] = static_cast<int8_t>(mapped);
                }

                // 预计算 8 位分块映射表，mapBoard 时三次查表即可替代逐位循环。
                for (uint32_t chunk = 0; chunk < 3; ++chunk) {
                    for (uint32_t byte = 0; byte < 256; ++byte) {
                        uint32_t mappedByte = 0u;
                        for (uint32_t bit = 0; bit < 8; ++bit) {
                            if ((byte & (1u << bit)) != 0u) {
                                const size_t pos = static_cast<size_t>(chunk * 8 + bit);
                                mappedByte |= NineChess::bitOf(
                                    symmetry.posMap[pos]);
                            }
                        }
                        symmetry.boardLut[chunk][byte] = mappedByte;
                    }
                }

                // 再建线映射：原三连线 -> 变换后对应的三连线。
                // 对九连棋还要顺便记录“原线内三个编号槽位如何重排”。
                for (uint32_t lineId = 0; lineId < chess.m_lineCount; ++lineId) {
                    const int32_t mappedPos[MILL] = {
                        symmetry.posMap[static_cast<size_t>(chess.m_linePos[lineId][0])],
                        symmetry.posMap[static_cast<size_t>(chess.m_linePos[lineId][1])],
                        symmetry.posMap[static_cast<size_t>(chess.m_linePos[lineId][2])]
                    };
                    const uint32_t mappedMask =
                        NineChess::bitOf(mappedPos[0]) | NineChess::bitOf(mappedPos[1]) | NineChess::bitOf(mappedPos[2]);

                    int32_t newLineId = -1;
                    for (uint32_t candidate = 0; candidate < chess.m_lineCount; ++candidate) {
                        if (chess.m_lineMasks[candidate] == mappedMask) {
                            newLineId = static_cast<int32_t>(candidate);
                            break;
                        }
                    }

                    symmetry.lineMap[lineId] = static_cast<int8_t>(newLineId);
                    if (newLineId < 0) {
                        continue;
                    }

                    for (int32_t targetIndex = 0; targetIndex < MILL; ++targetIndex) {
                        const int32_t targetPos = chess.m_linePos[newLineId][targetIndex];
                        uint8_t sourceIndex = 0u;
                        for (int32_t candidate = 0; candidate < MILL; ++candidate) {
                            if (mappedPos[candidate] == targetPos) {
                                sourceIndex = static_cast<uint8_t>(candidate);
                                break;
                            }
                        }
                        symmetry.targetSource[lineId][targetIndex] = sourceIndex;
                    }
                }
            }
        }
    }

    // 预计算逆视角：v' 满足 v'(v(pos)) == pos（点位映射是置换）。
    for (size_t i = 0; i < m_count; ++i) {
        m_inverse[i] = 0;
        for (size_t j = 0; j < m_count; ++j) {
            bool isInverse = true;
            for (int32_t pos = 0; pos < BOARD_SIZE; ++pos) {
                const int32_t mapped = m_variants[j].posMap[
                    static_cast<size_t>(m_variants[i].posMap[static_cast<size_t>(pos)])];
                if (mapped != pos) {
                    isInverse = false;
                    break;
                }
            }
            if (isInverse) {
                m_inverse[i] = j;
                break;
            }
        }
    }

    m_built = true;
    m_builtLineCount = chess.m_lineCount;
}

uint32_t NineChessSymmetry::mapBoard(uint32_t board, const SymmetryVariant& view,
    const NineChess& chess) const
{
    // 位棋盘映射本质上就是把每个 1 bit 搬到变换后的新位置（8 位分块查表）。
    const uint32_t bits = board & chess.m_validBoardMask;
    return view.boardLut[0][bits & 0xffu]
        | view.boardLut[1][(bits >> 8) & 0xffu]
        | view.boardLut[2][(bits >> 16) & 0xffu];
}

NineChess::MillKey NineChessSymmetry::mapMillKey(NineChess::MillKey key, const SymmetryVariant& view,
    const NineChess& chess) const
{
    // 九连棋的历史三连不只是“哪条线成三”，
    // 还包含“该线三个位置分别是哪几个编号的棋子”。
    // 因而对称变换后必须同时：
    // 1. 映射 lineId；
    // 2. 按新线的位置顺序重排 3 个 piece 编号。
    const uint32_t oldLineId = getMillKeyLineId(key);
    if (oldLineId >= chess.m_lineCount) {
        return key;
    }

    const int32_t newLineId = view.lineMap[oldLineId];
    if (newLineId < 0) {
        return key;
    }

    const uint32_t oldPieces[MILL] = {
        getMillKeyPiece0(key),
        getMillKeyPiece1(key),
        getMillKeyPiece2(key)
    };
    uint32_t newPieces[MILL] = {};
    for (int32_t targetIndex = 0; targetIndex < MILL; ++targetIndex) {
        newPieces[targetIndex] = oldPieces[view.targetSource[oldLineId][targetIndex]];
    }

    return makeMillKey(isMillKeyPlayer2(key), static_cast<uint32_t>(newLineId),
        newPieces[0], newPieces[1], newPieces[2]);
}

uint64_t NineChessSymmetry::viewHash(const NineChess& chess, const SymmetryVariant& view) const
{
    // 先把当前局面搬到“某个具体对称视角”下，再计算该视角的局面哈希。
    // 对于普通规则，轻量哈希已足够；
    // 对于九连棋，还要带上 numberBoards + millHistory 才能区分历史相关状态。
    //
    // 实现注意：
    // - 位棋盘映射是逐位的单射变换，mapBoard(a) & mapBoard(b) == mapBoard(a & b)，
    //   因此“映射后的层项”与“全量重算”逐位一致；
    // - 历史项经预计算 historyTable 查表后 XOR 累加，与逐条 mapMillKey 计算结果逐位一致；
    // - lite 基哈希直接用 hashLiteBoards，无需构造临时 ChessData。
    const uint32_t mappedP1 = mapBoard(chess.m_data.player1Board, view, chess);
    const uint32_t mappedP2 = mapBoard(chess.m_data.player2Board, view, chess);
    const uint32_t mappedForbidden = mapBoard(chess.m_data.forbiddenBoard, view, chess);

    const uint64_t liteHash = hashLiteBoards(chess.m_data.status, mappedP1, mappedP2,
        mappedForbidden);

    if (chess.m_rule.allowRepeatedMills) {
        return liteHash;
    }

    uint64_t layerAccum = 0;
    for (int32_t i = 0; i < NUMBERED_PIECE_COUNT; ++i) {
        layerAccum ^= hardHashLayerTerm(mapBoard(chess.m_data.numberBoards[i], view, chess),
            mappedP1, mappedP2, static_cast<uint32_t>(i));
    }

    uint64_t historyAccum = 0;
    const auto& histTable = historyTable()[view.index];
    for (const NineChess::MillKey key : chess.m_data.millHistory) {
        historyAccum ^= histTable[static_cast<uint32_t>(key) & MILL_KEY_USED_MASK];
    }

    return hardHashCombine(liteHash, layerAccum, historyAccum,
        chess.m_data.millHistory.size());
}

uint64_t NineChessSymmetry::canonicalHash(const NineChess& chess) const
{
    // 对每个等价变换都生成一个哈希，取最小值作为 canonical key。
    // 这样无论局面是原图、镜像图还是旋转后的图，都会落到同一个桶里。
    uint64_t bestHash = viewHash(chess, m_variants[0]);
    for (size_t i = 1; i < m_count; ++i) {
        const uint64_t current = viewHash(chess, m_variants[i]);
        if (current < bestHash) {
            bestHash = current;
        }
    }
    return bestHash;
}

size_t NineChessSymmetry::canonicalViewIndex(const NineChess& chess) const
{
    // 与 canonicalHash 使用完全相同的比较规则（并列取小索引），
    // 保证“规范化坐标帧”与 key 一一对应。
    uint64_t bestHash = viewHash(chess, m_variants[0]);
    size_t bestIndex = 0;
    for (size_t i = 1; i < m_count; ++i) {
        const uint64_t current = viewHash(chess, m_variants[i]);
        if (current < bestHash) {
            bestHash = current;
            bestIndex = i;
        }
    }
    return bestIndex;
}
