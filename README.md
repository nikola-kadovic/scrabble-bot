# Scrabble Bot

A Scrabble-playing AI built on a fast C++ game engine and an AlphaZero-style reinforcement learning pipeline.

## Overview

The design follows a clean two-layer split:

- **C++ core** — all game logic: dictionary, board, move generation, environments, and MCTS tree search. Compiled to a Python extension module (`_cpp_ext`) via pybind11.
- **Python RL layer** — self-play orchestration, replay buffer, and the training loop. The neural network inference function is a caller-supplied callable, keeping the training code framework-agnostic.

This separation keeps the hot path (move generation, MCTS simulations) in native code while leaving training logic flexible.

```
┌─────────────────────────────────────────────────────────────────┐
│  Python RL/Training Layer  (scrabble_bot/)                      │
│  MCTSAgent · ReplayBuffer · ScrabbleVecEnv                      │
└──────────────────────────────┬──────────────────────────────────┘
                               │  pybind11
                               ▼
┌─────────────────────────────────────────────────────────────────┐
│  C++ Core  (_cpp_ext)                                           │
│  Gaddag · Board · MoveGen · ScrabbleEnv · VectorizedEnv         │
│  MCTSTree · VectorizedMCTS (determinized PUCT)                  │
└─────────────────────────────────────────────────────────────────┘
```

---

## Game Engine (C++ Core)

### GADDAG

The dictionary is stored as a [GADDAG](https://en.wikipedia.org/wiki/GADDAG) — a directed acyclic word graph that encodes every word in both the forward and reverse directions, separated by a delimiter character (`◇`, U+25C7). This structure makes it possible to extend a partial word in *either* direction during move generation, which is essential for placing tiles next to letters already on the board.

**Implementation:** `cpp/include/scrabble/gaddag.hpp` · `cpp/src/gaddag.cpp`

- State nodes store 28 arcs (A–Z, BLANK, DELIMITER)
- Each state carries a `letters_that_make_a_word` bitmask (uint32_t, bits 0–25 = A–Z) to detect valid word endpoints without a separate traversal
- Arena-allocated: states live in a `vector<unique_ptr<State>>`; all internal traversal uses raw pointers (zero atomic refcount ops on the hot path)
- Binary cache at `temp/gaddag_<wordlist-stem>.bin` for fast startup (building from the NWL word list takes a few seconds; loading the cache is instant)

Word list used: NWL 2023 (`dictionary/nwl_2023.txt`).

See: [Gordon 1994 — A faster Scrabble move generation algorithm](https://users.cs.northwestern.edu/~robby/uc-courses/22001-2008-winter/faster-scrabble-gordon.pdf)

---

### Board

**Implementation:** `cpp/include/scrabble/board.hpp` · `cpp/src/board.cpp`

A 15×15 board with coordinates `(row, col)` and center at `(7, 7)`.

The board tracks two structures that drive move generation:

- **Anchor points** — empty squares adjacent to at least one placed tile. The move generator is seeded from anchor points; generating from every square would be wasteful. The center square `(7, 7)` is the initial anchor for the first move.
- **Cross-checks** — per-square bitmasks of letters that form valid words in the *perpendicular* direction. `horizontal_cross_checks[r][c]` lists letters valid for a horizontal placement (consulted during vertical move generation, and vice versa). These are recomputed after each `place_word()` call.

Square bonus types: `DOUBLE_LETTER`, `TRIPLE_LETTER`, `DOUBLE_WORD`, `TRIPLE_WORD`, `DEFAULT`.

---

### Move Generation

**Implementation:** `cpp/src/move_gen.cpp`

`Board::get_all_valid_moves(rack)` returns every legal move given a 7-tile rack. The algorithm is a backtracking search over the GADDAG, seeded from anchor points, in both horizontal and vertical orientations.

For each anchor:
1. **Case 1** — tiles already exist immediately to the left/above: consume them backward through the GADDAG, cross the DELIMITER, then extend right/below using rack tiles while consulting cross-checks.
2. **Case 2** — free space to the left/above: explore all left-extensions up to the nearest anchor or board edge, cross the DELIMITER at each valid prefix, then extend right.

Blanks are tried as each of the 26 letters. `calculate_score()` counts only newly placed tiles (pre-existing tiles contribute 0 to the turn score).

The outer anchor loop is parallelized with OpenMP. An `omp_in_parallel()` guard prevents nested parallelism when called from within a vectorized environment step.

See also (future parallel move-gen): [Daudjee & Keller 2006](https://cs.uwaterloo.ca/~kdaudjee/DaudjeeJPDC.pdf)

---

### ScrabbleEnv

**Implementation:** `cpp/include/scrabble/env.hpp` · `cpp/src/env.cpp`

A complete, copyable game state: board, both players' racks, scores, tile bag, and turn counter. Value semantics are intentional — each MCTS node holds a full copy of the game state at that point in the search tree, making tree search straightforward without snapshot/restore logic.

Interface: `reset()`, `step(action_idx)`, `get_valid_moves(...)`, `fill_observation(float*)`, `done`, `current_player`, `player_scores`.

**Moves:** a placement, an **exchange** or a pass. An exchange is legal when the bag holds at least 7 tiles: the player gives back 1 to 7 rack tiles, draws as many, and the given-back tiles are shuffled into the bag. It scores 0. Passes and exchanges are both *scoreless turns*.

**End of game** (official rules): the game ends when a player goes out (empties the rack while the bag is empty) or after six scoreless turns in a row (passes and exchanges). A player who goes out gets the value of the opponent's rack, and the opponent loses the same amount. After six scoreless turns, each player loses the value of their own rack. A blank is worth 0. The step reward is the mover's own score change / 500, penalty included. `VectorizedEnv.final_scores` keeps the final scores of a finished game, because the env starts a new game at once.

---

### VectorizedEnv

**Implementation:** `cpp/include/scrabble/vec_env.hpp` · `cpp/src/vec_env.cpp`

Runs N independent game environments in parallel and exposes zero-copy numpy buffers for use with GPU inference. All buffer writes go directly into pre-allocated arrays; no Python-side copies needed.

Key constants (also exported to Python):
- `OBS_DIM = 6368` — observation vector size per environment
- `OBS_BLANK_OFFSET = 6106` — start of the blank-tile plane
- `OBS_PUBLIC_OFFSET = 6331`, `OBS_PUBLIC_DIM = 37` — the public-information block
- `MAX_MOVES_PER_ENV = 4096` — maximum valid moves per position

**Observation layout** (6368 floats). It holds only what a real player can know: the board, the player's own rack and public information. The opponent's rack and the bag order are never in it.
- `[0..6074]` — 15×15×27 one-hot board encoding (indices 0–25 = A–Z, 26 = empty)
- `[6075..6101]` — current player's rack (27 floats, normalized by 1/7)
- `[6102..6105]` — metadata: `score0/500`, `score1/500`, `current_player`, `scoreless turns/6`
- `[6106..6330]` — 15×15 blank plane (1.0 where the tile on that square is a blank)
- `[6331..6367]` — public information, from the view of the player to move:
  - `+0..26` unseen tiles (bag + opponent rack) per letter, `count/12` (index 26 = blank). This is the full tile set minus the board minus the player's own rack.
  - `+27` bag size / 86; `+28` opponent rack size / 7; `+29` 1.0 if an exchange is allowed
  - `+30` own score / 500; `+31` opponent score / 500
  - `+32..35` opponent's last action, one-hot: none, placement, exchange, pass
  - `+36` tiles in the opponent's last placement or exchange / 7

**Shared buffers:** `obs_buf_`, `action_buf_`, `reward_buf_`, `done_buf_`, `move_coords_`, `move_letters_`, `move_is_blank_`, `move_scores_`, `num_moves_buf_`. The move list holds the placements, then the exchanges (coords `(-2, -2, -2, -2)`, letters = the tiles given back, 26 with `is_blank=1` for a blank, score 0), then the pass, always last (coords `(-1, -1, -1, -1)`, score 0). When a position has more legal moves than fit, only the highest-scoring placements are kept, so buffer slot `i` and `step(i)` always name the same move.

---

## AlphaZero Training Pipeline (Python)

### MCTS

**Spec:** `docs/mcts_spec.md`  
**C++:** `cpp/include/scrabble/mcts.hpp` · `cpp/src/mcts.cpp`  
**Python:** `scrabble_bot/mcts.py`

Determinized PUCT search (ISMCTS) with small delta nodes:

- **No hidden information.** Each simulation starts from a copy of the root with the opponent's rack and the bag order sampled again from the unseen tiles. The search never sees the real opponent rack or the future draws.
- **Delta nodes.** A node stores only the move that leads to it (a 16-byte `Action`, identified by its content, not by a move-list index), plus N, W, P and an availability count. The state is rebuilt by replaying the path in each simulation.
- **Availability-based PUCT:** `Q(a) + c_puct · P(a) · √available(a) / (1 + N(a))`. A child that is legal only in some samples is not over-explored.
- **Widening.** When a sample has legal moves that are not children yet, the node is evaluated again and the best new moves (by prior) are added, up to `max_children` legal children per sample.
- **Batching.** `VectorizedMCTS` holds one tree per game and gives one leaf per tree per network call, in the same buffer layout as `VectorizedEnv`.

- **Exploration bound.** The move list is sorted by a static value, score + leave (`cpp/src/leave.cpp`: a rough table of tile values, with penalties for duplicates and a poor vowel balance; in the endgame, twice the face value of the kept tiles). The search explores only the first `explore_bound` moves of that list, plus the pass. The priors are the network's softmax over those moves. No move is removed: the network still scores every move, and `explore_bound = 0` turns the bound off.

Defaults (`MCTSConfig`): `c_puct = 1.5`, `max_children = 64`, `explore_bound = 64`, `dirichlet_alpha = 0.03`, `dirichlet_epsilon = 0.25`, `value_scale = 200`. Terminal value: `tanh((score_to_move − score_other) / 200)`.

`MCTSAgent.self_play()` plays games with the search (temperature 1 for the first 15 plies, then greedy) and pushes `(obs, visit distribution, z, n_moves)` into the `ReplayBuffer` when each game ends.

---

### ReplayBuffer

**Implementation:** `scrabble_bot/replay_buffer.py`

A fixed-capacity ring buffer storing AlphaZero-style training transitions:

| Field | Shape | Description |
|---|---|---|
| `obs` | `[capacity, OBS_DIM]` | Board observations |
| `mcts_policy` | `[capacity, MAX_MOVES_PER_ENV]` | MCTS visit-count distribution (normalized) |
| `value_target` | `[capacity]` | Game outcome from player's perspective |
| `n_moves` | `[capacity]` | Valid move count (for loss masking) |

Interface: `push(obs, policy, z, n_moves)`, `push_batch(...)`, `sample(batch_size)`.

---

## Project Status

| Component | Status |
|---|---|
| GADDAG construction + binary caching | Done |
| Board (anchors, cross-checks, scoring) | Done |
| Move generation (backtracking, blanks, OpenMP) | Done |
| ScrabbleEnv (single game, pybind11 bindings) | Done |
| VectorizedEnv (N parallel envs, zero-copy buffers) | Done |
| MCTS (determinized PUCT, VectorizedMCTS) | Done |
| MCTSAgent self-play | Done |
| ReplayBuffer | Done |
| Training loop | Not yet |
| Neural network (policy + value heads) | Not yet |
| Full training run | Not yet |

---

## Directory Layout

```
cpp/
  include/scrabble/
    gaddag.hpp          GADDAG trie + caching
    board.hpp           15×15 board, anchors, cross-checks
    letter.hpp          Letter enum, scores, cross-check helpers
    move.hpp            Move struct (start, end, letters, score)
    point.hpp           Point struct (row, col)
    env.hpp             ScrabbleEnv — single copyable game state
    vec_env.hpp         VectorizedEnv — N parallel games + numpy buffers
    mcts.hpp            Action, MCTSTree, VectorizedMCTS
  src/
    gaddag.cpp
    board.cpp
    move_gen.cpp        Backtracking move generation
    env.cpp
    vec_env.cpp         OpenMP-parallelized step_all()
    mcts.cpp            Determinized PUCT search
  bindings/
    bindings.cpp        pybind11 module (_cpp_ext)
  tests/
    test_*.cpp          Catch2 unit tests

scrabble_bot/
  __init__.py           Re-exports from _cpp_ext
  mcts.py               run_search, select_actions, MCTSAgent (self-play)
  vec_env.py            ScrabbleVecEnv wrapper + TestingValuationFunction
  replay_buffer.py      AlphaZero replay buffer
  _cpp_ext.pyi          Pyright type stubs for C++ extension
  tests/                Python integration tests (pytest)

docs/
  mcts_spec.md          MCTS specification

dictionary/
  nwl_2023.txt          NWL 2023 word list (not in repo)

temp/                   Runtime cache — gitignored
  gaddag_nwl_2023.bin   Binary GADDAG cache
```

---

## Build & Test

```bash
# Install Python deps + compile C++ extension
uv sync

# Force rebuild after editing .cpp files
uv sync --reinstall-package scrabble-bot

# Manual CMake iteration (faster for C++ changes)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release

# C++ unit tests (Catch2)
ctest --test-dir build --output-on-failure -C Release

# Python integration tests
uv run pytest scrabble_bot/tests/ -v

# C++ formatting / linting
make format        # format all C++ files in place
make format_check  # check formatting
make tidy          # run clang-tidy
```

**Note on Python versions:** `uv run python` uses Python 3.10 from `.venv`. Running `cmake --build` directly targets the system Python — always use `uv sync --reinstall-package scrabble-bot` to rebuild for the correct interpreter.

---

## References

- [Project notes (Google Doc)](https://docs.google.com/document/d/16_-B3DHRCVCkZi3WHuQVkJozqjU1rVUT7LSJb320K1w/edit)
- [Gordon 1994 — A faster Scrabble move generation algorithm](https://users.cs.northwestern.edu/~robby/uc-courses/22001-2008-winter/faster-scrabble-gordon.pdf) — the GADDAG data structure and backtracking move generation algorithm implemented here
- [Daudjee & Keller 2006 — Parallel Scrabble move generation](https://cs.uwaterloo.ca/~kdaudjee/DaudjeeJPDC.pdf) — future direction for parallelized move generation
- [Lerer et al. 2019 — Improving policies via search in cooperative partially observable games](https://arxiv.org/abs/1910.06591) — batched inference for deep RL
- [Stanford AA228 2019 — GADDAG + Q-Learning for Scrabble](https://web.stanford.edu/class/aa228/reports/2019/final41.pdf) — prior work demonstrating GADDAG effectiveness and Q-learning feasibility for Scrabble valuation
