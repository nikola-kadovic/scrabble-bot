#include "scrabble/mcts.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace scrabble {

static_assert(sizeof(Action) == 16, "Action must stay 16 bytes");

// ── Action ───────────────────────────────────────────────────────────────────

Action action_from_move(const Board& board, const Move& move) {
  if (move.is_pass()) return Action::pass();
  if (move.is_exchange()) {
    Action a;
    a.is_pass = 0;
    a.is_exchange = 1;
    if (move.letters.empty() || move.letters.size() > 7) {
      throw std::invalid_argument("action_from_move: an exchange gives back 1 to 7 tiles");
    }
    for (Letter t : move.letters) a.tiles[a.num_new++] = t;  // BLANK stays BLANK
    return a;
  }
  Action a;
  a.is_pass = 0;
  a.row = static_cast<int8_t>(move.start.row);
  a.col = static_cast<int8_t>(move.start.col);
  a.vertical = (move.start.col == move.end.col && move.start.row != move.end.row) ? 1 : 0;
  a.length = static_cast<uint8_t>(move.letters.size());
  const int dr = a.vertical ? 1 : 0;
  const int dc = a.vertical ? 0 : 1;
  for (int k = 0; k < a.length; k++) {
    const int r = move.start.row + k * dr;
    const int c = move.start.col + k * dc;
    if (board.board[r][c] != Letter::BLANK) continue;  // existing tile
    if (a.num_new >= 7) throw std::invalid_argument("action_from_move: more than 7 new tiles");
    if (move.is_blank[k]) a.blank_mask |= static_cast<uint8_t>(1u << a.num_new);
    a.tiles[a.num_new++] = move.letters[k];
  }
  return a;
}

Move move_from_action(const Board& board, const Action& action) {
  if (action.is_pass) return Move::pass();
  if (action.is_exchange) {
    return Move::exchange(
        std::vector<Letter>(action.tiles.begin(), action.tiles.begin() + action.num_new));
  }
  const int dr = action.vertical ? 1 : 0;
  const int dc = action.vertical ? 0 : 1;
  std::vector<Letter> letters;
  std::vector<bool> is_blank;
  letters.reserve(action.length);
  is_blank.reserve(action.length);
  int next_new = 0;
  for (int k = 0; k < action.length; k++) {
    const int r = action.row + k * dr;
    const int c = action.col + k * dc;
    if (board.board[r][c] != Letter::BLANK) {
      letters.push_back(board.board[r][c]);
      is_blank.push_back(false);
    } else {
      letters.push_back(action.tiles[next_new]);
      is_blank.push_back(((action.blank_mask >> next_new) & 1u) != 0);
      next_new++;
    }
  }
  const Point start{action.row, action.col};
  const Point end{action.row + dr * (action.length - 1), action.col + dc * (action.length - 1)};
  const int score =
      board.calculate_score(letters, is_blank, start.row, start.col, action.vertical != 0);
  return Move{start, end, std::move(letters), std::move(is_blank), score};
}

bool rack_can_play(const std::vector<Letter>& rack, const Action& action) {
  if (action.is_pass) return true;
  std::array<int, 27> have{};
  for (Letter l : rack) have[static_cast<uint8_t>(l)]++;
  for (int i = 0; i < action.num_new; i++) {
    const Letter need = ((action.blank_mask >> i) & 1u) ? Letter::BLANK : action.tiles[i];
    if (--have[static_cast<uint8_t>(need)] < 0) return false;
  }
  return true;
}

// ── MCTSTree ─────────────────────────────────────────────────────────────────

MCTSTree::MCTSTree(MCTSConfig config, uint32_t seed) : config_(config), rng_(seed) {
  if (config_.max_children < 1) throw std::invalid_argument("max_children must be >= 1");
  if (config_.explore_bound < 0) throw std::invalid_argument("explore_bound must be >= 0");
}

int MCTSTree::candidate_count(int n_regular) const {
  const int bounded =
      config_.explore_bound > 0 ? std::min(n_regular, config_.explore_bound) : n_regular;
  return bounded + 1;  // + pass
}

void MCTSTree::set_root(const ScrabbleEnv& env) {
  root_state_.emplace(env);
  root_state_->drop_move_cache();  // copied once per simulation: keep it small
  root_player_ = env.current_player();
  nodes_.clear();
  nodes_.emplace_back();  // root
  pending_state_.reset();
}

float MCTSTree::terminal_value(const ScrabbleEnv& state) const {
  const int p = state.current_player();
  const auto& s = state.player_scores();
  return std::tanh(static_cast<float>(s[p] - s[1 - p]) / config_.value_scale);
}

bool MCTSTree::select_leaf() {
  if (!root_state_) throw std::logic_error("select_leaf: call set_root first");
  if (pending_state_) throw std::logic_error("select_leaf: a leaf is already pending");

  ScrabbleEnv state = *root_state_;
  state.determinize(root_player_, rng_);

  path_.assign(1, 0);
  movers_.assign(1, -1);
  int32_t node = 0;
  std::vector<int32_t> avail;
  const auto k_max = static_cast<size_t>(config_.max_children);

  while (true) {
    if (state.done()) {
      backup(terminal_value(state), state.current_player());
      return false;
    }
    if (!nodes_[node].expanded) {
      pending_mode_ = LeafMode::EXPAND;
      pending_state_.emplace(std::move(state));
      return true;
    }

    // Children that are legal in this sample: board is fixed along the path, so
    // only the rack matters.
    avail.clear();
    const auto& rack = state.rack(state.current_player());
    for (int32_t c = nodes_[node].first_child; c != -1; c = nodes_[c].next_sibling) {
      if (rack_can_play(rack, nodes_[c].action)) {
        avail.push_back(c);
        nodes_[c].available++;
      }
    }

    // Widen when this sample has legal moves that are not children yet.
    if (!nodes_[node].complete && avail.size() < k_max) {
      const auto legal =
          static_cast<size_t>(candidate_count(static_cast<int>(state.valid_moves().size())));
      if (avail.size() < std::min(k_max, legal)) {
        pending_mode_ = LeafMode::WIDEN;
        pending_available_ = static_cast<int>(avail.size());
        pending_state_.emplace(std::move(state));
        return true;
      }
    }

    // PUCT over the available children.
    int32_t best = -1;
    float best_score = -1e30f;
    for (int32_t c : avail) {
      const Node& ch = nodes_[c];
      const float q = ch.visits > 0 ? ch.value_sum / static_cast<float>(ch.visits) : 0.0f;
      const float u = config_.c_puct * ch.prior * std::sqrt(static_cast<float>(ch.available)) /
                      (1.0f + static_cast<float>(ch.visits));
      if (q + u > best_score) {
        best_score = q + u;
        best = c;
      }
    }

    if (best < 0) throw std::logic_error("select_leaf: no legal child");  // cannot happen: pass

    movers_.push_back(static_cast<int8_t>(state.current_player()));
    path_.push_back(best);
    state.play(move_from_action(state.board(), nodes_[best].action));
    node = best;
  }
}

void MCTSTree::add_child(int32_t parent, const Action& action, float prior, int32_t move_index) {
  Node child;
  child.action = action;
  child.prior = prior;
  child.move_index = move_index;
  child.next_sibling = nodes_[parent].first_child;
  nodes_.push_back(child);
  nodes_[parent].first_child = static_cast<int32_t>(nodes_.size() - 1);
}

void MCTSTree::expand_and_backup(const float* logits, int n_moves, float value) {
  if (!pending_state_) throw std::logic_error("expand_and_backup: no pending leaf");
  const ScrabbleEnv& state = *pending_state_;
  const auto& moves = state.valid_moves();
  const int n = static_cast<int>(moves.size()) + 1;  // + pass
  if (n_moves != n) {
    throw std::invalid_argument("expand_and_backup: expected " + std::to_string(n) +
                                " logits, got " + std::to_string(n_moves));
  }

  // Candidates: the first B regular moves of the sorted list, and the pass (n - 1).
  const int n_cand = candidate_count(n - 1);
  std::vector<int> cand(n_cand);
  std::iota(cand.begin(), cand.end() - 1, 0);
  cand.back() = n - 1;

  // Priors: softmax of the logits over the candidates of this sample.
  std::vector<float> probs(n, 0.0f);
  float mx = -1e30f;
  for (int j : cand) mx = std::max(mx, logits[j]);
  float sum = 0.0f;
  for (int j : cand) {
    probs[j] = std::exp(logits[j] - mx);
    sum += probs[j];
  }
  for (int j : cand) probs[j] /= sum;

  std::vector<int> order = cand;  // candidates, best prior first
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return probs[a] > probs[b]; });

  const int32_t leaf = path_.back();
  const Board& board = state.board();
  auto action_at = [&](int j) {
    return j < n - 1 ? action_from_move(board, moves[j]) : Action::pass();
  };

  if (pending_mode_ == LeafMode::EXPAND) {
    const int take = std::min(n_cand, config_.max_children);
    const bool is_root = (leaf == 0);
    std::vector<float> priors(take);
    for (int i = 0; i < take; i++) priors[i] = probs[order[i]];
    if (is_root && config_.dirichlet_epsilon > 0.0f && take > 1) {
      std::gamma_distribution<float> gamma(config_.dirichlet_alpha, 1.0f);
      std::vector<float> noise(take);
      float noise_sum = 0.0f;
      for (float& x : noise) {
        x = gamma(rng_);
        noise_sum += x;
      }
      if (noise_sum > 0.0f) {
        for (int i = 0; i < take; i++) {
          priors[i] = (1.0f - config_.dirichlet_epsilon) * priors[i] +
                      config_.dirichlet_epsilon * noise[i] / noise_sum;
        }
      }
    }
    for (int i = take - 1; i >= 0; i--) add_child(leaf, action_at(order[i]), priors[i], order[i]);
    nodes_[leaf].expanded = true;
    nodes_[leaf].complete = is_root;  // the root player's rack is the same in every sample
  } else {
    // WIDEN: add moves that are not children yet, best prior first.
    std::vector<Action> existing;
    for (int32_t c = nodes_[leaf].first_child; c != -1; c = nodes_[c].next_sibling) {
      existing.push_back(nodes_[c].action);
    }
    int need = std::min(config_.max_children, n_cand) - pending_available_;
    for (int i = 0; i < n_cand && need > 0; i++) {
      const Action a = action_at(order[i]);
      if (std::find(existing.begin(), existing.end(), a) != existing.end()) continue;
      add_child(leaf, a, probs[order[i]], order[i]);
      need--;
    }
  }

  const int leaf_player = state.current_player();
  pending_state_.reset();
  backup(value, leaf_player);
}

void MCTSTree::backup(float value, int leaf_player) {
  nodes_[0].visits++;
  for (size_t i = 1; i < path_.size(); i++) {
    Node& nd = nodes_[path_[i]];
    nd.visits++;
    nd.value_sum += (movers_[i] == leaf_player) ? value : -value;
  }
}

void MCTSTree::root_visits(float* out, int size) const {
  std::fill(out, out + size, 0.0f);
  for (int32_t c = nodes_.front().first_child; c != -1; c = nodes_[c].next_sibling) {
    const int j = nodes_[c].move_index;
    if (j >= 0 && j < size) out[j] = static_cast<float>(nodes_[c].visits);
  }
}

// ── VectorizedMCTS ───────────────────────────────────────────────────────────

VectorizedMCTS::VectorizedMCTS(int num_trees, MCTSConfig config, uint32_t seed) {
  if (num_trees < 1) throw std::invalid_argument("num_trees must be >= 1");
  trees_.reserve(num_trees);
  for (int i = 0; i < num_trees; i++) {
    trees_.emplace_back(config, seed + static_cast<uint32_t>(i) * 7919u);
  }
  const auto n = static_cast<size_t>(num_trees);
  const size_t slots = n * MAX_MOVES_PER_ENV;
  leaf_obs_.assign(n * OBS_DIM, 0.0f);
  leaf_coords_.assign(slots * 4, 0);
  leaf_letters_.assign(slots * 7, 26u);
  leaf_is_blank_.assign(slots * 7, 0u);
  leaf_scores_.assign(slots, 0);
  leaf_num_moves_.assign(n, 0);
  leaf_tree_.assign(n, -1);
  root_visits_.assign(slots, 0.0f);
}

void VectorizedMCTS::set_roots(const VectorizedEnv& vec_env) {
  if (vec_env.num_envs() != num_trees()) {
    throw std::invalid_argument("set_roots: num_envs must equal num_trees");
  }
  for (int i = 0; i < num_trees(); i++) trees_[i].set_root(vec_env.env(i));
  num_leaves_ = 0;
}

void VectorizedMCTS::set_root(int tree, const ScrabbleEnv& env) {
  trees_.at(tree).set_root(env);
  num_leaves_ = 0;
}

int VectorizedMCTS::select_leaves() {
  const int n = num_trees();
  for (int i = 0; i < n; i++) {
    if (trees_[i].has_pending()) throw std::logic_error("select_leaves: leaves are pending");
  }
  std::vector<uint8_t> has_leaf(n, 0);
#pragma omp parallel for schedule(dynamic, 1)
  for (int i = 0; i < n; i++) has_leaf[i] = trees_[i].select_leaf() ? 1 : 0;

  num_leaves_ = 0;
  for (int i = 0; i < n; i++) {
    if (has_leaf[i]) leaf_tree_[num_leaves_++] = i;
  }

#pragma omp parallel for schedule(dynamic, 1)
  for (int k = 0; k < num_leaves_; k++) {
    const ScrabbleEnv& st = trees_[leaf_tree_[k]].pending_state();
    st.fill_observation(leaf_obs_.data() + static_cast<size_t>(k) * OBS_DIM);
    const size_t base = static_cast<size_t>(k) * MAX_MOVES_PER_ENV;
    leaf_num_moves_[k] = st.get_valid_moves(
        leaf_coords_.data() + base * 4, leaf_letters_.data() + base * 7,
        leaf_is_blank_.data() + base * 7, leaf_scores_.data() + base, MAX_MOVES_PER_ENV);
  }
  return num_leaves_;
}

void VectorizedMCTS::expand_and_backup(const float* logits, const float* values, int k) {
  if (k != num_leaves_) {
    throw std::invalid_argument("expand_and_backup: expected " + std::to_string(num_leaves_) +
                                " leaves, got " + std::to_string(k));
  }
  for (int j = 0; j < k; j++) {
    trees_[leaf_tree_[j]].expand_and_backup(logits + static_cast<size_t>(j) * MAX_MOVES_PER_ENV,
                                            leaf_num_moves_[j], values[j]);
  }
  num_leaves_ = 0;
}

void VectorizedMCTS::compute_root_visits() {
  for (int i = 0; i < num_trees(); i++) {
    trees_[i].root_visits(root_visits_.data() + static_cast<size_t>(i) * MAX_MOVES_PER_ENV,
                          MAX_MOVES_PER_ENV);
  }
}

}  // namespace scrabble
