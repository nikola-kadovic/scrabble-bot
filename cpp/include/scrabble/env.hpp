#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "scrabble/board.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/move.hpp"

namespace scrabble {

constexpr int OBS_BLANK_OFFSET = 6106;
// Public information block (see fill_observation).
constexpr int OBS_PUBLIC_OFFSET = OBS_BLANK_OFFSET + 15 * 15;  // 6331
constexpr int OBS_PUBLIC_DIM = 37;
constexpr int OBS_DIM = OBS_PUBLIC_OFFSET + OBS_PUBLIC_DIM;  // 6368

// An exchange is allowed only when the bag holds at least this many tiles.
constexpr int MIN_BAG_FOR_EXCHANGE = 7;
// Six scoreless turns in a row (passes and exchanges) end the game.
constexpr int MAX_SCORELESS_TURNS = 6;

// The last action of a player, as the other player sees it.
enum class LastAction : uint8_t { NONE = 0, PLACEMENT, EXCHANGE, PASS };
constexpr int MAX_MOVES_PER_ENV = 4096;
// Regular moves kept per position; the last buffer slot is always the pass move.
constexpr int MAX_REGULAR_MOVES = MAX_MOVES_PER_ENV - 1;

// Single Scrabble game environment. Copyable (Board is a value type) for MCTS cloning.
class ScrabbleEnv {
 public:
  // reward = the mover's own score change / 500, end-of-game rack penalty included.
  struct StepResult {
    float reward;
    bool done;
  };

  explicit ScrabbleEnv(std::shared_ptr<Gaddag> dict, uint32_t seed = 0);
  ScrabbleEnv(const ScrabbleEnv&) = default;
  ScrabbleEnv& operator=(const ScrabbleEnv&) = default;

  // Reset to a fresh game (re-shuffles bag, draws new racks, clears board).
  void reset();

  // Write OBS_DIM floats to buf. Everything is public information, or the rack of
  // the player to move; the opponent's rack and the bag order are never in it.
  //   [0..6074]    board 15×15×27 one-hot  (ch26 == empty)
  //   [6075..6101] rack 27 floats          (count/7.0 per letter)
  //   [6102..6105] metadata                (score0/500, score1/500, player, scoreless/6)
  //   [6106..6330] blank plane 15×15       (1.0 where the tile is a blank)
  //   [6331..6367] public information, from the view of the player to move:
  //     +0..26  unseen tiles (bag + opponent rack) per letter, count/12 (26 = blank)
  //     +27     bag size / 86
  //     +28     opponent rack size / 7
  //     +29     1.0 if an exchange is allowed (bag >= 7)
  //     +30     own score / 500
  //     +31     opponent score / 500
  //     +32..35 opponent's last action one-hot: none, placement, exchange, pass
  //     +36     tiles in the opponent's last placement or exchange / 7
  void fill_observation(float* buf) const noexcept;

  // Write move data into pre-allocated caller-owned arrays. The entries are:
  //  - placements: the highest-scoring ones, so that all entries fit in MAX_MOVES_PER_ENV;
  //  - exchanges (when the bag holds >= 7 tiles): one per distinct set of rack tiles;
  //    coords=(-2,-2,-2,-2), letters = the tiles given back (26 with is_blank=1 for a
  //    blank), score 0;
  // placements and exchanges together sorted by static value (score + leave, see
  // leave.hpp), best first; then
  //  - the pass move, always last: coords=(-1,-1,-1,-1), letters=26-filled, score=0.
  // Returns number of entries written (including pass). Index i < count - 1 in the
  // buffer is the same move as step(i), and step(count - 1) passes.
  // Throws std::invalid_argument if max_n is too small to hold every entry.
  int get_valid_moves(int8_t* coords,    // [max_n × 4]  start_r,c end_r,c
                      uint8_t* letters,  // [max_n × 7]  new-tile letters (26=unused)
                      uint8_t* is_blank, // [max_n × 7]  1 if blank tile
                      int16_t* scores,   // [max_n]
                      int max_n) const;

  // Python-friendly: returns list of Move objects with pass as last sentinel.
  std::vector<Move> get_all_valid_moves_py() const;

  // Play move action_idx, or pass when action_idx >= the number of regular moves.
  // Throws std::out_of_range for a negative action_idx.
  StepResult step(int action_idx);

  // Play any move (placement, exchange or pass) given by its content. Used by tree search.
  StepResult play(const Move& move);

  // Placement: legal on the board, and the rack holds its new tiles.
  StepResult step_move(const Move& move);
  // Exchange: give back `tiles` (from the rack), draw as many, shuffle them into the bag.
  // Throws std::logic_error when the bag holds fewer than MIN_BAG_FOR_EXCHANGE tiles.
  StepResult step_exchange(const std::vector<Letter>& tiles);
  StepResult step_pass();

  // The regular moves of the current position (placements then exchanges; pass not
  // included), in the same order as get_valid_moves() and step().
  const std::vector<Move>& valid_moves() const {
    ensure_moves_valid();
    return cached_moves_;
  }

  // Free the move cache (for example before the state is copied many times).
  // Static value (score + leave) of each entry of valid_moves(); the list is sorted
  // by it, best first.
  const std::vector<float>& static_values() const {
    ensure_moves_valid();
    return cached_static_;
  }
  void drop_move_cache() {
    cached_static_.clear();
    cached_moves_.clear();
    cached_moves_.shrink_to_fit();
    moves_dirty_ = true;
  }

  // Determinization: sample again what `perspective` cannot see. The opponent's
  // rack and the bag form one pool of unseen tiles; the pool is sorted (so the
  // result depends only on its contents), shuffled with rng, and dealt back:
  // a new opponent rack of the same size, and the rest as the bag. The env's own
  // random generator (used when an exchange shuffles the bag) is seeded from rng.
  void determinize(int perspective, std::mt19937& rng);

  // Accessors (for tests and Python bindings)
  bool done() const { return done_; }
  int current_player() const { return current_player_; }
  // Scoreless turns in a row (passes and exchanges).
  int consecutive_passes() const { return consecutive_passes_; }
  LastAction last_action(int player) const { return last_action_[player]; }
  int last_action_tiles(int player) const { return last_action_tiles_[player]; }
  // Tiles that `player` cannot see (the bag and the opponent's rack), per Letter.
  std::array<int, 27> unseen_counts(int player) const;
  const std::array<int, 2>& player_scores() const { return scores_; }
  const std::vector<Letter>& rack(int player) const { return racks_[player]; }
  const Board& board() const { return board_; }

  // Test/debug hook: replace a player's rack. Does not return tiles to the bag.
  void set_rack(int player, std::vector<Letter> rack) {
    racks_[player] = std::move(rack);
    moves_dirty_ = true;
  }

  // Test/debug hook: replace the bag (the last tile is drawn first). At most 100 tiles.
  void set_bag(const std::vector<Letter>& tiles);
  int bag_remaining() const { return bag_end_; }

 private:
  std::shared_ptr<Gaddag> dict_;
  Board board_;
  std::mt19937 rng_;
  std::array<Letter, 100> bag_{};
  int bag_end_{100};  // bag_[0..bag_end_-1] are remaining tiles

  std::array<std::vector<Letter>, 2> racks_;
  int current_player_{0};
  std::array<int, 2> scores_{0, 0};
  bool done_{false};
  int consecutive_passes_{0};
  std::array<LastAction, 2> last_action_{LastAction::NONE, LastAction::NONE};
  std::array<int, 2> last_action_tiles_{0, 0};

  mutable std::vector<Move> cached_moves_;
  mutable std::vector<float> cached_static_;
  mutable bool moves_dirty_{true};

  int rack_value(int player) const;  // sum of tile values; a blank is 0
  StepResult scoreless_turn();       // after a pass or an exchange
  void add_exchange_moves(std::vector<Move>& moves) const;
  // score + leave value; `unseen` = unseen_counts(current player)
  float static_value(const Move& move, const std::array<int, 27>& unseen) const;
  void init_bag();
  void draw_tiles(int player, int count);
  void ensure_moves_valid() const;
};

}  // namespace scrabble
