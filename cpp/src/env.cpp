#include "scrabble/env.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>

#include "scrabble/leave.hpp"

namespace scrabble {

// Standard 100-tile Scrabble bag distribution.
static constexpr std::pair<Letter, int> BAG_DIST[27] = {
    {Letter::A, 9},   {Letter::B, 2},  {Letter::C, 2},  {Letter::D, 4},
    {Letter::E, 12},  {Letter::F, 2},  {Letter::G, 3},  {Letter::H, 2},
    {Letter::I, 9},   {Letter::J, 1},  {Letter::K, 1},  {Letter::L, 4},
    {Letter::M, 2},   {Letter::N, 6},  {Letter::O, 8},  {Letter::P, 2},
    {Letter::Q, 1},   {Letter::R, 6},  {Letter::S, 4},  {Letter::T, 6},
    {Letter::U, 4},   {Letter::V, 2},  {Letter::W, 2},  {Letter::X, 1},
    {Letter::Y, 2},   {Letter::Z, 1},  {Letter::BLANK, 2},
};

ScrabbleEnv::ScrabbleEnv(std::shared_ptr<Gaddag> dict, uint32_t seed)
    : dict_(std::move(dict)), board_(dict_), rng_(seed) {
  init_bag();
  std::shuffle(bag_.begin(), bag_.end(), rng_);
  draw_tiles(0, 7);
  draw_tiles(1, 7);
}

void ScrabbleEnv::init_bag() {
  int idx = 0;
  for (auto [letter, count] : BAG_DIST) {
    for (int i = 0; i < count; i++) bag_[idx++] = letter;
  }
}

void ScrabbleEnv::draw_tiles(int player, int count) {
  for (int i = 0; i < count; i++) {
    racks_[player].push_back(bag_[--bag_end_]);
  }
}

void ScrabbleEnv::reset() {
  board_ = Board(dict_);
  bag_end_ = 100;
  init_bag();
  std::shuffle(bag_.begin(), bag_.end(), rng_);
  racks_[0].clear();
  racks_[1].clear();
  draw_tiles(0, 7);
  draw_tiles(1, 7);
  current_player_ = 0;
  scores_ = {0, 0};
  done_ = false;
  consecutive_passes_ = 0;
  last_action_ = {LastAction::NONE, LastAction::NONE};
  last_action_tiles_ = {0, 0};
  moves_dirty_ = true;
  cached_moves_.clear();
}

void ScrabbleEnv::ensure_moves_valid() const {
  if (!moves_dirty_) return;
  cached_static_.clear();
  if (done_) {
    cached_moves_.clear();
  } else {
    cached_moves_ = board_.get_all_valid_moves(racks_[current_player_]);
    std::vector<Move> exchanges;
    add_exchange_moves(exchanges);
    // Keep the move list the same size as the buffer, so that buffer slot i and
    // step(i) always name the same move. All exchanges are kept (at most 127);
    // placements are cut to the highest-scoring ones.
    const int max_placements = MAX_REGULAR_MOVES - static_cast<int>(exchanges.size());
    if (static_cast<int>(cached_moves_.size()) > max_placements) {
      std::stable_sort(cached_moves_.begin(), cached_moves_.end(),
                       [](const Move& a, const Move& b) { return a.score > b.score; });
      cached_moves_.erase(cached_moves_.begin() + max_placements, cached_moves_.end());
    }
    cached_moves_.insert(cached_moves_.end(), std::make_move_iterator(exchanges.begin()),
                         std::make_move_iterator(exchanges.end()));

    // Sort order: static value (score + leave), best first. Ties keep the
    // generator's order, so the order is deterministic.
    const int n = static_cast<int>(cached_moves_.size());
    const TileCounts unseen = unseen_counts(current_player_);
    std::vector<float> value(n);
    for (int i = 0; i < n; i++) value[i] = static_value(cached_moves_[i], unseen);
    std::vector<int> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return value[a] > value[b]; });
    std::vector<Move> sorted;
    sorted.reserve(n);
    cached_static_.reserve(n);
    for (int i : order) {
      sorted.push_back(std::move(cached_moves_[i]));
      cached_static_.push_back(value[i]);
    }
    cached_moves_ = std::move(sorted);
  }
  moves_dirty_ = false;
}

float ScrabbleEnv::static_value(const Move& move, const std::array<int, 27>& unseen) const {
  TileCounts leave = count_tiles(racks_[current_player_]);
  if (move.is_exchange()) {
    for (Letter t : move.letters) leave[static_cast<uint8_t>(t)]--;
  } else if (move.is_placement()) {
    const bool vertical = move.start.col == move.end.col && move.start.row != move.end.row;
    for (int k = 0; k < static_cast<int>(move.letters.size()); k++) {
      const int r = move.start.row + (vertical ? k : 0);
      const int c = move.start.col + (vertical ? 0 : k);
      if (board_.board[r][c] != Letter::BLANK) continue;  // a tile already on the board
      leave[move.is_blank[k] ? 26 : static_cast<uint8_t>(move.letters[k])]--;
    }
  }
  // Tiles drawn after the move are unknown; the leave is what stays on the rack.
  return static_cast<float>(move.score) + leave_value(leave, bag_end_, unseen);
}

void ScrabbleEnv::fill_observation(float* buf) const noexcept {
  // ── Board encoding: 15×15×27 = 6075 floats ─────────────────────────────────
  for (int r = 0; r < BOARD_ROWS; r++) {
    for (int c = 0; c < BOARD_COLS; c++) {
      float* sq = buf + static_cast<ptrdiff_t>(r * BOARD_COLS + c) * 27;  // NOLINT
      std::fill(sq, sq + 27, 0.0f);
      Letter l = board_.board[r][c];
      if (l == Letter::BLANK) {
        sq[26] = 1.0f;  // empty square
      } else {
        sq[static_cast<uint8_t>(l)] = 1.0f;
      }
    }
  }
  // ── Rack encoding: 27 floats at offset 6075 ──────────────────────────────
  float* rack_buf = buf + 6075;
  std::fill(rack_buf, rack_buf + 27, 0.0f);
  for (Letter l : racks_[current_player_]) {
    rack_buf[static_cast<uint8_t>(l)] += 1.0f / 7.0f;
  }
  // ── Metadata: 4 floats at offset 6102 ────────────────────────────────────
  float* meta = buf + 6102;
  meta[0] = static_cast<float>(scores_[0]) / 500.0f;
  meta[1] = static_cast<float>(scores_[1]) / 500.0f;
  meta[2] = static_cast<float>(current_player_);
  meta[3] = static_cast<float>(consecutive_passes_) / 6.0f;
  // ── Blank plane: 225 floats at offset 6106 ───────────────────────────────
  float* blank_plane = buf + OBS_BLANK_OFFSET;
  for (int r = 0; r < BOARD_ROWS; r++) {
    for (int c = 0; c < BOARD_COLS; c++) {
      blank_plane[r * BOARD_COLS + c] = board_.blank_tiles[r][c] ? 1.0f : 0.0f;
    }
  }
  // ── Public information: 37 floats at offset 6331 ─────────────────────────
  const int me = current_player_;
  const int opp = 1 - me;
  float* pub = buf + OBS_PUBLIC_OFFSET;
  std::fill(pub, pub + OBS_PUBLIC_DIM, 0.0f);
  const auto unseen = unseen_counts(me);
  for (int i = 0; i < 27; i++) pub[i] = static_cast<float>(unseen[i]) / 12.0f;
  pub[27] = static_cast<float>(bag_end_) / 86.0f;
  pub[28] = static_cast<float>(racks_[opp].size()) / 7.0f;
  pub[29] = bag_end_ >= MIN_BAG_FOR_EXCHANGE ? 1.0f : 0.0f;
  pub[30] = static_cast<float>(scores_[me]) / 500.0f;
  pub[31] = static_cast<float>(scores_[opp]) / 500.0f;
  pub[32 + static_cast<int>(last_action_[opp])] = 1.0f;
  pub[36] = static_cast<float>(last_action_tiles_[opp]) / 7.0f;
}

std::array<int, 27> ScrabbleEnv::unseen_counts(int player) const {
  // Public count: the full tile set, minus tiles on the board (a blank on the
  // board counts as a blank), minus the player's own rack.
  std::array<int, 27> counts{};
  for (auto [letter, count] : BAG_DIST) counts[static_cast<uint8_t>(letter)] = count;
  for (int r = 0; r < BOARD_ROWS; r++) {
    for (int c = 0; c < BOARD_COLS; c++) {
      if (board_.board[r][c] == Letter::BLANK) continue;
      const Letter tile = board_.blank_tiles[r][c] ? Letter::BLANK : board_.board[r][c];
      counts[static_cast<uint8_t>(tile)]--;
    }
  }
  for (Letter l : racks_[player]) counts[static_cast<uint8_t>(l)]--;
  return counts;
}

void ScrabbleEnv::add_exchange_moves(std::vector<Move>& moves) const {
  if (bag_end_ < MIN_BAG_FOR_EXCHANGE) return;
  // Distinct letters on the rack and how many of each.
  std::array<int, 27> have{};
  for (Letter l : racks_[current_player_]) have[static_cast<uint8_t>(l)]++;
  std::vector<std::pair<Letter, int>> kinds;
  for (int i = 0; i < 27; i++) {
    if (have[i] > 0) kinds.emplace_back(static_cast<Letter>(i), have[i]);
  }
  // Every distinct non-empty sub-multiset of the rack, as a mixed-radix counter.
  std::vector<int> take(kinds.size(), 0);
  while (true) {
    size_t k = 0;
    while (k < kinds.size() && take[k] == kinds[k].second) take[k++] = 0;
    if (k == kinds.size()) break;  // wrapped around: all subsets done
    take[k]++;
    std::vector<Letter> tiles;
    for (size_t j = 0; j < kinds.size(); j++) tiles.insert(tiles.end(), take[j], kinds[j].first);
    moves.push_back(Move::exchange(std::move(tiles)));
  }
}

int ScrabbleEnv::get_valid_moves(int8_t* coords, uint8_t* letters, uint8_t* is_blank,
                                  int16_t* scores, int max_n) const {
  if (max_n <= 0) return 0;
  ensure_moves_valid();

  int n = static_cast<int>(cached_moves_.size());  // <= MAX_REGULAR_MOVES
  int count = n + 1;                               // +1 for the pass move
  if (count > max_n) {
    throw std::invalid_argument("get_valid_moves: max_n=" + std::to_string(max_n) +
                                " is too small for " + std::to_string(count) + " entries");
  }
  int num_regular = n;

  for (int j = 0; j < num_regular; j++) {
    const Move& move = cached_moves_[j];

    if (move.is_exchange()) {
      for (int k = 0; k < 4; k++) coords[j * 4 + k] = Move::EXCHANGE_ROW;
      scores[j] = 0;
      const int n_tiles = static_cast<int>(move.letters.size());
      for (int k = 0; k < 7; k++) {
        letters[j * 7 + k] = k < n_tiles ? static_cast<uint8_t>(move.letters[k]) : 26u;
        is_blank[j * 7 + k] = (k < n_tiles && move.is_blank[k]) ? 1u : 0u;
      }
      continue;
    }

    // Coordinates
    coords[j * 4 + 0] = static_cast<int8_t>(move.start.row);
    coords[j * 4 + 1] = static_cast<int8_t>(move.start.col);
    coords[j * 4 + 2] = static_cast<int8_t>(move.end.row);
    coords[j * 4 + 3] = static_cast<int8_t>(move.end.col);

    // Score (clamped to int16_t range)
    scores[j] = static_cast<int16_t>(std::min(move.score, static_cast<int>(INT16_MAX)));

    // Letters: only NEW tiles (positions currently empty on the board)
    bool vertical = (move.start.col == move.end.col && move.start.row != move.end.row);
    int dr = vertical ? 1 : 0;
    int dc = vertical ? 0 : 1;
    int word_len = static_cast<int>(move.letters.size());

    int new_idx = 0;
    for (int k = 0; k < word_len && new_idx < 7; k++) {
      int r = move.start.row + k * dr;
      int c = move.start.col + k * dc;
      if (board_.board[r][c] == Letter::BLANK) {
        letters[j * 7 + new_idx] = static_cast<uint8_t>(move.letters[k]);
        is_blank[j * 7 + new_idx] = move.is_blank[k] ? 1u : 0u;
        new_idx++;
      }
    }
    // Pad unused slots with 26 (BLANK sentinel)
    for (int k = new_idx; k < 7; k++) {
      letters[j * 7 + k] = 26u;
      is_blank[j * 7 + k] = 0u;
    }
  }

  // Pass move (always last): coords = (-1,-1,-1,-1), letters = 26-filled, score = 0
  int last = count - 1;
  coords[last * 4 + 0] = -1;
  coords[last * 4 + 1] = -1;
  coords[last * 4 + 2] = -1;
  coords[last * 4 + 3] = -1;
  scores[last] = 0;
  for (int k = 0; k < 7; k++) {
    letters[last * 7 + k] = 26u;
    is_blank[last * 7 + k] = 0u;
  }

  return count;
}

std::vector<Move> ScrabbleEnv::get_all_valid_moves_py() const {
  ensure_moves_valid();
  std::vector<Move> result = cached_moves_;
  // Pass sentinel: start=end=(-1,-1), empty letters, score=0
  result.push_back(Move::pass());
  return result;
}

ScrabbleEnv::StepResult ScrabbleEnv::step(int action_idx) {
  if (action_idx < 0) {
    throw std::out_of_range("step: action_idx must be >= 0, got " + std::to_string(action_idx));
  }
  ensure_moves_valid();
  if (action_idx >= static_cast<int>(cached_moves_.size())) return step_pass();
  const Move move = cached_moves_[action_idx];  // a copy: play() changes the cache
  return play(move);
}

ScrabbleEnv::StepResult ScrabbleEnv::play(const Move& move) {
  if (move.is_pass()) return step_pass();
  if (move.is_exchange()) return step_exchange(move.letters);
  return step_move(move);
}

int ScrabbleEnv::rack_value(int player) const {
  int value = 0;
  for (Letter l : racks_[player]) value += get_letter_score(l);  // a blank is worth 0
  return value;
}

ScrabbleEnv::StepResult ScrabbleEnv::step_pass() {
  last_action_[current_player_] = LastAction::PASS;
  last_action_tiles_[current_player_] = 0;
  return scoreless_turn();
}

ScrabbleEnv::StepResult ScrabbleEnv::step_exchange(const std::vector<Letter>& tiles) {
  if (bag_end_ < MIN_BAG_FOR_EXCHANGE) {
    throw std::logic_error("step_exchange: the bag must hold at least 7 tiles");
  }
  if (tiles.empty() || tiles.size() > RACK_SIZE) {
    throw std::invalid_argument("step_exchange: give back 1 to 7 tiles");
  }
  auto& rack = racks_[current_player_];
  std::vector<Letter> remaining = rack;
  for (Letter t : tiles) {
    auto it = std::find(remaining.begin(), remaining.end(), t);
    if (it == remaining.end()) {
      throw std::invalid_argument("step_exchange: a tile is not on the rack");
    }
    remaining.erase(it);
  }
  rack = std::move(remaining);
  // Draw first, then put the given-back tiles into the bag and shuffle it.
  draw_tiles(current_player_, static_cast<int>(tiles.size()));
  for (Letter t : tiles) bag_[bag_end_++] = t;
  std::shuffle(bag_.begin(), bag_.begin() + bag_end_, rng_);

  last_action_[current_player_] = LastAction::EXCHANGE;
  last_action_tiles_[current_player_] = static_cast<int>(tiles.size());
  return scoreless_turn();
}

ScrabbleEnv::StepResult ScrabbleEnv::scoreless_turn() {
  consecutive_passes_++;
  int score_change = 0;
  if (consecutive_passes_ >= MAX_SCORELESS_TURNS) {
    done_ = true;
    // Game ends after six scoreless turns: each player loses their own rack value.
    const std::array<int, 2> penalty = {rack_value(0), rack_value(1)};
    scores_[0] -= penalty[0];
    scores_[1] -= penalty[1];
    score_change = -penalty[current_player_];
  }
  const float reward = static_cast<float>(score_change) / 500.0f;
  current_player_ = 1 - current_player_;
  moves_dirty_ = true;
  return {reward, done_};
}

ScrabbleEnv::StepResult ScrabbleEnv::step_move(const Move& move) {
  consecutive_passes_ = 0;
  last_action_[current_player_] = LastAction::PLACEMENT;

  // Determine which positions are new tiles BEFORE placing
  bool vertical = (move.start.col == move.end.col && move.start.row != move.end.row);
  int dr = vertical ? 1 : 0;
  int dc = vertical ? 0 : 1;
  int word_len = static_cast<int>(move.letters.size());

  std::vector<Letter> tiles_to_remove;
  tiles_to_remove.reserve(7);
  for (int k = 0; k < word_len; k++) {
    int r = move.start.row + k * dr;
    int c = move.start.col + k * dc;
    if (board_.board[r][c] == Letter::BLANK) {
      // New tile: remove blank if played as blank, otherwise remove the letter
      tiles_to_remove.push_back(move.is_blank[k] ? Letter::BLANK : move.letters[k]);
    }
  }

  last_action_tiles_[current_player_] = static_cast<int>(tiles_to_remove.size());

  // Place the move and update score
  int score_gained = board_.place_word(move);
  scores_[current_player_] += score_gained;

  // Remove consumed tiles from rack
  auto& rack = racks_[current_player_];
  for (Letter tile : tiles_to_remove) {
    auto it = std::find(rack.begin(), rack.end(), tile);
    if (it != rack.end()) rack.erase(it);
  }

  // Draw replacement tiles from bag
  int to_draw = std::min(7 - static_cast<int>(rack.size()), bag_end_);
  draw_tiles(current_player_, to_draw);

  // Game over when a player empties their rack and the bag is empty. The player
  // who goes out gets the opponent's rack value; the opponent loses it.
  if (rack.empty() && bag_end_ == 0) {
    done_ = true;
    const int opp = 1 - current_player_;
    const int penalty = rack_value(opp);
    scores_[current_player_] += penalty;
    scores_[opp] -= penalty;
    score_gained += penalty;
  }
  const float reward = static_cast<float>(score_gained) / 500.0f;

  // Switch player and invalidate move cache
  current_player_ = 1 - current_player_;
  moves_dirty_ = true;

  return {reward, done_};
}

void ScrabbleEnv::determinize(int perspective, std::mt19937& rng) {
  const int opp = 1 - perspective;
  std::vector<Letter> pool(bag_.begin(), bag_.begin() + bag_end_);
  pool.insert(pool.end(), racks_[opp].begin(), racks_[opp].end());
  std::sort(pool.begin(), pool.end());
  std::shuffle(pool.begin(), pool.end(), rng);

  const auto n_opp = static_cast<std::ptrdiff_t>(racks_[opp].size());
  racks_[opp].assign(pool.begin(), pool.begin() + n_opp);
  std::copy(pool.begin() + n_opp, pool.end(), bag_.begin());  // bag_end_ is unchanged

  rng_.seed(rng());  // later exchanges in this sample shuffle with sampled randomness
  if (current_player_ == opp) moves_dirty_ = true;
}

void ScrabbleEnv::set_bag(const std::vector<Letter>& tiles) {
  if (tiles.size() > bag_.size()) throw std::invalid_argument("set_bag: more than 100 tiles");
  std::copy(tiles.begin(), tiles.end(), bag_.begin());
  bag_end_ = static_cast<int>(tiles.size());
  moves_dirty_ = true;  // exchanges depend on the bag size
}

}  // namespace scrabble
