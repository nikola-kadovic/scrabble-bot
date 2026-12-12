#pragma once

// Determinized PUCT tree search (ISMCTS) with delta nodes. See docs/mcts_spec.md.

#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <vector>

#include "scrabble/board.hpp"
#include "scrabble/env.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/move.hpp"
#include "scrabble/vec_env.hpp"

namespace scrabble {

struct MCTSConfig {
  float c_puct = 1.5f;
  int max_children = 64;  // K: most children legal in one sample
  // B: the search explores only the first B regular moves of the sorted move list
  // (static value = score + leave, best first), plus the pass. The network still
  // scores every move; the priors are its softmax over these candidates. 0: no bound.
  int explore_bound = 64;
  float dirichlet_alpha = 0.03f;
  float dirichlet_epsilon = 0.25f;  // 0 turns root noise off
  float value_scale = 200.0f;       // terminal value = tanh(score difference / value_scale)
};

// A move identified by its content (16 bytes): a placement, an exchange or a pass.
// Rebuild the full Move with move_from_action() on the board where it is played.
struct Action {
  int8_t row = -1;
  int8_t col = -1;
  uint8_t vertical = 0;
  uint8_t length = 0;
  uint8_t num_new = 0;     // tiles played from the rack
  uint8_t blank_mask = 0;  // bit i: tiles[i] was played from a blank
  uint8_t is_pass = 1;
  uint8_t is_exchange = 0;        // tiles[0..num_new) are the rack tiles given back
  std::array<Letter, 7> tiles{};  // new tiles in board order (the letter they show)
  Letter pad = Letter::BLANK;

  bool operator==(const Action&) const = default;
  static Action pass() { return Action{}; }
};

Action action_from_move(const Board& board, const Move& move);
Move move_from_action(const Board& board, const Action& action);
// True when the rack holds the tiles the action needs (a blank for each blank bit).
bool rack_can_play(const std::vector<Letter>& rack, const Action& action);

class MCTSTree {
 public:
  struct Node {
    Action action;           // the move from the parent
    float prior = 0.0f;      // P(s, a)
    float value_sum = 0.0f;  // W(s, a), from the view of the player who played `action`
    int32_t visits = 0;      // N(s, a)
    int32_t available = 0;   // parent visits in which `action` was legal
    int32_t first_child = -1;
    int32_t next_sibling = -1;
    int32_t move_index = -1;  // index in the move list at expansion (root: the game's list)
    bool expanded = false;
    bool complete = false;  // every legal move is a child in every sample (the root)
  };

  explicit MCTSTree(MCTSConfig config = {}, uint32_t seed = 0);

  // Start a new search from a copy of `env`.
  void set_root(const ScrabbleEnv& env);

  // Run one simulation. Returns true when it stops at a leaf that needs the
  // network (see pending_state()); false when it ended in a terminal state and
  // was backed up at once.
  bool select_leaf();

  // The sampled state at the pending leaf. Its get_valid_moves() order is the
  // order of the logits for expand_and_backup().
  const ScrabbleEnv& pending_state() const { return *pending_state_; }

  // Finish the pending simulation: priors = softmax(logits[0..n_moves)) over the
  // pending moves (pass last), value from the view of the player to move there.
  void expand_and_backup(const float* logits, int n_moves, float value);

  // Visit count of each root move, by index in the root game's move list.
  // `out` must hold at least the number of root moves (pass included).
  void root_visits(float* out, int size) const;

  const std::vector<Node>& nodes() const { return nodes_; }
  const Node& root() const { return nodes_.front(); }
  bool has_pending() const { return pending_state_.has_value(); }

 private:
  enum class LeafMode : uint8_t { EXPAND, WIDEN };

  MCTSConfig config_;
  std::mt19937 rng_;
  std::optional<ScrabbleEnv> root_state_;
  int root_player_ = 0;
  std::vector<Node> nodes_;

  // The simulation that waits for the network.
  std::optional<ScrabbleEnv> pending_state_;
  std::vector<int32_t> path_;   // node indices, root first
  std::vector<int8_t> movers_;  // movers_[i]: player who played path_[i]'s action
  LeafMode pending_mode_ = LeafMode::EXPAND;
  int pending_available_ = 0;  // children legal in this sample (WIDEN)

  // Number of candidates (pass included) in a sample whose move list has n_regular
  // regular moves.
  int candidate_count(int n_regular) const;
  float terminal_value(const ScrabbleEnv& state) const;
  void backup(float value, int leaf_player);
  void add_child(int32_t parent, const Action& action, float prior, int32_t move_index);
};

// N trees, one per game, with batched leaf buffers in the VectorizedEnv layout.
class VectorizedMCTS {
 public:
  VectorizedMCTS(int num_trees, MCTSConfig config = {}, uint32_t seed = 0);

  void set_roots(const VectorizedEnv& vec_env);
  void set_root(int tree, const ScrabbleEnv& env);

  // One simulation in each tree (OpenMP). Fills the leaf buffers and returns the
  // number of leaves K that need the network.
  int select_leaves();

  // logits: [K × MAX_MOVES_PER_ENV], values: [K], in leaf order.
  void expand_and_backup(const float* logits, const float* values, int k);

  // Fill root_visits_ ([N × MAX_MOVES_PER_ENV]) from the trees.
  void compute_root_visits();

  int num_trees() const { return static_cast<int>(trees_.size()); }
  int num_leaves() const { return num_leaves_; }
  const MCTSTree& tree(int i) const { return trees_.at(i); }

  // Leaf buffers (first num_leaves() rows are valid).
  std::vector<float> leaf_obs_;          // [N × OBS_DIM]
  std::vector<int8_t> leaf_coords_;      // [N × MAX_MOVES_PER_ENV × 4]
  std::vector<uint8_t> leaf_letters_;    // [N × MAX_MOVES_PER_ENV × 7]
  std::vector<uint8_t> leaf_is_blank_;   // [N × MAX_MOVES_PER_ENV × 7]
  std::vector<int16_t> leaf_scores_;     // [N × MAX_MOVES_PER_ENV]
  std::vector<int32_t> leaf_num_moves_;  // [N]
  std::vector<int32_t> leaf_tree_;       // [N]  tree index of each leaf
  std::vector<float> root_visits_;       // [N × MAX_MOVES_PER_ENV]

 private:
  std::vector<MCTSTree> trees_;
  int num_leaves_ = 0;
};

}  // namespace scrabble
