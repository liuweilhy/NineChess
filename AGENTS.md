# Repository Instructions

## Project Overview

- This repository contains three Visual Studio projects in `D:\My program\QT\NineChess\ninechess.sln`.
- `NineChess` is the Qt GUI application.
- `NineChessConsole` is the console harness for rule, command, and model regression testing.
- `tests\RuleHarness.vcxproj` is the rule unit-test harness; it links only `NineChess\src\ninechess.cpp` (no Qt) and takes a rule index (0..3) as its argument, driven by `tests\Invoke-RuleHarness.ps1`.
- The solution also holds two non-building `Solution Items` folders: `Solution Items` (root docs) and `benchmark` (benchmark drivers, tools and build scripts). Neither takes part in any build.

## Architecture Boundaries

- `D:\My program\QT\NineChess\NineChess\src\ninechess.*` is the pure game core.
- `NineChess` owns rules, board state, command parsing, geometric transforms, hashing, and win/draw state.
- Do not put time limits or step limits back into `Rule`, `ChessData`, or other pure model structures.
- `D:\My program\QT\NineChess\NineChess\src\gamecontroller.*` owns match and session concerns: clocks, step limits, timeout adjudication, forced AI move on timeout, and UI coordination.
- External adjudication must go through `adjudicateWin()` or `adjudicateDraw()`.
- `giveup()` means resignation only.

## Rules And Commands

- Built-in rules are `0 ChengSanQi`, `1 DaSanQi (12-piece)`, `2 JiuLianQi` (default), and `3 Nine Men's Morris`.
- Core and console coordinates are 0-based: `c=0..2`, `p=0..7`.
- Command text conventions are `(c,p)`, `(c1,p1)->(c2,p2)`, `-(c,p)`, `-0`, `-1`, and `==`.
- The game-setup command `r<rule>s<steps>t<minutes>` (e.g. `r2s100t10`, segments optional in any order, `0` = unlimited) records rule and time/step limits at the head of saved game records. It is parsed by `parseSetupCommand()` in the core, applied by `GameController` and `NineChessConsole`; the model itself does not enforce limits. Records are pure command streams; a timeout loss is written as the loser's `-0`/`-1` on save.

## AI Notes

- `D:\My program\QT\NineChess\NineChess\src\ninechess_ai_ab.*` is the Alpha-Beta AI.
- The current AI is bitboard-based and should prefer the fast no-validation APIs `chooseFast()`, `placeFast()`, and `captureFast()`.
- Symmetry-aware transposition lookup is intentional. Equivalent positions under inner/outer turn, mirror, vertical flip, and discrete rotation may share cached scores.
- When hashing `ACTION_PLACE` states, remember that `selectedPos` is part of the effective search state.
- Documentation layout: `AI_SUMMARY.md` is the general overview shared by all algorithms; each algorithm has its own manual (`AI_ALPHABETA.md` is the Alpha-Beta engine's full logic explanation and parameter reference, including hardcoded constants and A/B methodology). When changing AI behavior or parameters, update the per-algorithm manual, not the overview.
- Sentinel semantics: `SearchOptions::winPressureWeight` and `pointValueWeight` have NO -1 sentinel — their defaults (150/16) apply only when the field is left unset, and an explicitly passed -1 participates in evaluation as -1. By contrast, `stalematePressureWeight` / `forkThreatWeight` / `millSafetyWeight` treat any negative value as "use the rule-table default". A benchmark driver that passed -1 as "default" invalidated the original 2026-09 evalab_A/B/C experiments (fixed; see `benchmark/results/evalab_*/CORRECTION.md`).
- Benchmark methodology: 80-game arms of the 8-thread Lazy SMP engine differ by about 5 wins even with identical configs; treat smaller deltas as noise and use deterministic single-thread seeded matches or larger samples before drawing conclusions. Alternating first move between odd/even games is mandatory for `vs`-style A/B.

## Naming And Compatibility

- Prefer the new field names from `ninechess_common.h`.
- Do not reintroduce old union aliases or legacy duplicated names.
- Keep names such as `piecesPerSide`, `minPiecesToSurvive`, `hasDiagonalLines`, `hasForbiddenPoints`, and `allowFlying`.

## Version And Localisation

- `NineChess/src/ninechess_version.h` is the single source of the version number (currently 2.3). `NineChess.rc` uses it for FILEVERSION/PRODUCTVERSION and `ninechesswindow.cpp` uses it for the window title and the About dialog; never hardcode a version string anywhere else. Keep the header listed in `ninechess.pro`, `ninechess.vcxproj` and the `.filters` file.
- The model must not depend on Qt. Model-visible text (rule names, rule descriptions, status-bar tips) goes out through `NineChess::setTextTranslator()` / `NineChess::translateText()` with context `"NineChess"`; callers with no hook installed (console, tests, benchmark drivers) receive the untouched source text, so their output must not change.
- `NineChess::getTip()` now returns a translated `std::string` built from a template (`m_tip`) plus `%1`..`%9` arguments (`m_tipArgs`). Keep new tips in template form so that switching the UI language takes effect without replaying the game.
- UI translations live in `NineChess/translations/ninechess_<code>.ts` for ten languages (zh_CN, zh_TW, en, ja, ko, de, fr, ru, es, pt). After adding or editing translatable strings, run `lupdate` then `lrelease`; every `.qm` must be registered in `ninechesswindow.qrc` under prefix `/i18n` (and listed in the MSBuild project), otherwise the language fails to load and only a qWarning appears.

## Benchmark Result Index

- `benchmark/` holds the match drivers plus frozen engine snapshots used for AI strength A/B. Engine-generation labels are defined in `benchmark/README.md` and every published result is indexed in `benchmark/results/RESULTS_INDEX.md`; update both whenever a new run is added.
- Any AI strength change must be validated per the「AI Agent 对战规范」section of `benchmark/README.md` (2026-10): baseline = the last git commit's engine snapshot (`benchmark/head_engine/`, namespace `nchead`); protocol = rules 0..3 × 20 games per side, d10/8 threads/5s/80 plies; per-rule decisive margins under 10 wins are noise; node-count and equal-weight value checks are screening only, never strength conclusions. Several textbook experiments were rejected in play there (mate-distance/null-move pruning, IIR, "symmetric" LMR re-search trigger, full-game gap randomness) — do not reintroduce them without re-running the full protocol.
- The 2026-10 campaign originally pinned the baseline to commit `42980e5`; the `head_engine` snapshot is refreshed to the then-current git HEAD before each campaign (`78396b4` on 2026-10-30, refreshed to `3b4aeea` on 2026-12-29 for the fixed-depth optimization campaign), and the standing rule is "baseline = last git commit, refresh `head_engine/` (and delete `benchmark/obj/head`) before each new campaign". Single-rule 40-game samples swing far more than the "±5 per 80 games" rule (rule 1 moved +3 → −10 between seeds) — use at least two seeds per rule before concluding. Further rejected in this round: midgame near-gap randomness (`randomGapMid`), lead-scaled repetition penalty (`repetitionLeadScale`), flying-mobility discount (`flyingMobilityWhenBehind`), and globally disabling cross-class tie randomization (`randomTieAcrossGroups=false`, helps rule 1 but costs rule 3). Details in `AI_ALPHABETA.md` §0/§6 and `benchmark/results/sprint3_2026-10/REPORT.md`.

## Encoding And Formatting

- Encoding and line endings are split by file class. `.editorconfig` and `.gitattributes` are the executable form of this contract and must stay aligned with the tree.
- Source and documentation (`*.cpp`, `*.h`, `*.pro`, `*.ui`, `*.qrc`, `*.ts`, `*.qtvscr`, `*.md`, `*.txt`, `*.bat`, `*.ps1`, ...): UTF-8 **without** BOM, CRLF. `benchmark/linux/*.sh` stays LF so it runs on Linux.
- MSBuild/VS files (`*.sln`, `*.vcxproj`, `*.vcxproj.filters`, `*.vcxproj.user`, `*.props`, `*.targets`): UTF-8 **with** BOM, CRLF. MSBuild's `.sln` parser falls back to the system ANSI code page when the file has no BOM (the `HIGHCHAR` comment in `dotnet/msbuild` `SolutionFile.cs`), so keep the BOM and never rely on a BOM-less solution/project file to carry a non-ASCII name.
- `*.rc`: UTF-16LE with **exactly one** BOM, CRLF — what the VS resource editor writes. It must stay `binary` in `.gitattributes`: marking it `text` makes git insert `0D` before every `0A` byte, which corrupts the file on checkout (the UTF-16 `0A` byte is often a character's high byte).
- Git has no attribute for "force this encoding/BOM"; only line endings are machine-enforced. The BOM side is enforced by `.editorconfig` `charset` (for new files) plus review.
- The frozen engine copies under `benchmark/old_engine/` and `benchmark/may_engine/` keep their original encoding (UTF-8 with BOM); do not re-encode or re-indent them.
- `.qm`, `*.png`, `*.wav`, `*.ico` stay binary; never let a text conversion touch them.
- The project is configured to compile with `/utf-8`, which also covers the BOM-less sources.

## Build Notes

- All three projects are x64-only; do not reintroduce Win32 configurations. The exes (NineChess.exe, NineChessConsole.exe, RuleHarness.exe) build into the unified solution-level `<solution root>\x64\Debug|Release\`; intermediate files stay per-project (`NineChess\debug|release`, `NineChessConsole\Debug|Release`, `tests\Debug|Release`). NineChess keeps its intermediate dir lowercase `debug`/`release` because the QtMoc moc_predefs.h path and include dirs reference it.
- Test scripts (`tests\Invoke-RuleHarness.ps1`, `tests\Run-ConsoleBlackBoxTests.ps1`, `tests\Run-MatchBattery.ps1`) build solution targets (`msbuild ninechess.sln /t:RuleHarness|NineChessConsole ...`), never the standalone vcxproj — building a vcxproj directly leaves `$(SolutionDir)` undefined and the exe lands in the project folder instead of the unified output dir.
- The GUI project currently uses Qt 5.15.2 (`msvc2019_64`) with MSVC toolset `v143` (VS2022; switched from `v142` in 2026-09).
- `D:\My program\QT\NineChess\NineChess\ninechess.pro` is kept in sync with the MSBuild project for source lists and `/utf-8`.
- For quick model sanity checks, prefer `NineChessConsole` before changing GUI behavior.
