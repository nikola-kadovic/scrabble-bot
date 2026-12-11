#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "scrabble/env.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/mcts.hpp"
#include "scrabble/vec_env.hpp"

using namespace scrabble;

namespace {

std::shared_ptr<Gaddag> make_gaddag(const std::vector<std::string>& words) {
  auto g = std::make_shared<Gaddag>();
  g->build_from_words(words);
  return g;
}

const std::vector<std::string>& words() {
  static const std::vector<std::string> w = {
      "AA",  "AB",  "AD",  "AE",  "AG",  "AH",  "AI",  "AL",  "AM",  "AN",  "AR",  "AS",
      "AT",  "AW",  "AX",  "AY",  "BA",  "BE",  "BI",  "BO",  "BY",  "DA",  "DE",  "DO",
      "ED",  "EF",  "EH",  "EL",  "EM",  "EN",  "ER",  "ES",  "ET",  "EX",  "FA",  "FE",
      "GI",  "GO",  "HA",  "HE",  "HI",  "HO",  "ID",  "IF",  "IN",  "IS",  "IT",  "JO",
      "KA",  "KI",  "LA",  "LI",  "LO",  "MA",  "ME",  "MI",  "MO",  "MU",  "MY",  "NA",
      "NE",  "NO",  "NU",  "OD",  "OE",  "OF",  "OH",  "OM",  "ON",  "OP",  "OR",  "OS",
      "OW",  "OX",  "OY",  "PA",  "PE",  "PI",  "QI",  "RE",  "SH",  "SI",  "SO",  "TA",
      "TE",  "TI",  "TO",  "UH",  "UM",  "UN",  "UP",  "UR",  "US",  "UT",  "WE",  "WO",
      "XI",  "XU",  "YA",  "YE",  "YO",  "ZA",  "ATE", "EAT", "TEA", "TEN", "NET", "RAT",
      "TAR", "ART", "SAT", "SET", "SIT", "TIN", "NIT", "ONE", "EON", "TOE", "ORE", "ROE"};
  return w;
}

// An env a few moves into a game, so the bag and both racks are in play.
ScrabbleEnv mid_game_env(const std::shared_ptr<Gaddag>& g, uint32_t seed) {
  ScrabbleEnv env(g, seed);
  for (int i = 0; i < 4 && !env.done(); i++) env.step(0);
  return env;
}

// Deterministic evaluation that uses only the pending state:
// logits = move scores (pass = 0), value = scaled score difference.
void evaluate(const ScrabbleEnv& st, std::vector<float>& logits, float& value) {
  const auto& moves = st.valid_moves();
  logits.assign(moves.size() + 1, 0.0f);
  for (size_t j = 0; j < moves.size(); j++) logits[j] = static_cast<float>(moves[j].score) / 10.0f;
  const int p = st.current_player();
  value = std::tanh(static_cast<float>(st.player_scores()[p] - st.player_scores()[1 - p]) / 200.0f);
}

void run(MCTSTree& tree, int sims) {
  std::vector<float> logits;
  float value = 0.0f;
  for (int s = 0; s < sims; s++) {
    if (!tree.select_leaf()) continue;
    evaluate(tree.pending_state(), logits, value);
    tree.expand_and_backup(logits.data(), static_cast<int>(logits.size()), value);
  }
}

std::vector<Letter> sorted(std::vector<Letter> v) {
  std::sort(v.begin(), v.end());
  return v;
}

}  // namespace

// ── Action ───────────────────────────────────────────────────────────────────

TEST_CASE("Action round-trips every move, blanks included", "[mcts][action]") {
  auto g = make_gaddag(words());
  ScrabbleEnv env = mid_game_env(g, 5);
  env.set_rack(env.current_player(),
               {Letter::A, Letter::T, Letter::E, Letter::BLANK, Letter::N, Letter::O, Letter::R});
  const auto& moves = env.valid_moves();
  REQUIRE(!moves.empty());
  for (const auto& m : moves) {
    const Action a = action_from_move(env.board(), m);
    CHECK(sizeof(a) == 16);
    CHECK(rack_can_play(env.rack(env.current_player()), a));
    const Move back = move_from_action(env.board(), a);
    CHECK(back.start == m.start);
    CHECK(back.end == m.end);
    CHECK(back.letters == m.letters);
    CHECK(back.is_blank == m.is_blank);
    CHECK(back.score == m.score);
  }
  CHECK(action_from_move(env.board(), Move{Point{-1, -1}, Point{-1, -1}, {}, {}, 0}).is_pass);
}

TEST_CASE("rack_can_play needs a blank for each blank bit", "[mcts][action]") {
  Action a;
  a.is_pass = 0;
  a.num_new = 2;
  a.tiles = {Letter::A, Letter::T};
  a.blank_mask = 0b10;  // T from a blank
  CHECK(rack_can_play({Letter::A, Letter::BLANK}, a));
  CHECK_FALSE(rack_can_play({Letter::A, Letter::T}, a));
  CHECK_FALSE(rack_can_play({Letter::BLANK}, a));
  CHECK(rack_can_play({}, Action::pass()));
}

// ── Determinization ──────────────────────────────────────────────────────────

TEST_CASE("determinize keeps public information and sizes", "[mcts][determinize]") {
  auto g = make_gaddag(words());
  ScrabbleEnv env = mid_game_env(g, 11);
  const int me = env.current_player();
  const int opp = 1 - me;

  std::mt19937 rng(123);
  ScrabbleEnv d = env;
  d.determinize(me, rng);

  CHECK(d.rack(me) == env.rack(me));
  CHECK(d.rack(opp).size() == env.rack(opp).size());
  CHECK(d.bag_remaining() == env.bag_remaining());
  CHECK(d.player_scores() == env.player_scores());
  CHECK(d.current_player() == env.current_player());

  // Some seed gives the opponent a different rack.
  bool changed = false;
  for (uint32_t s = 0; s < 20 && !changed; s++) {
    std::mt19937 r(s);
    ScrabbleEnv e = env;
    e.determinize(me, r);
    if (sorted(e.rack(opp)) != sorted(env.rack(opp))) changed = true;
  }
  CHECK(changed);
}

TEST_CASE("determinize depends only on public information", "[mcts][determinize]") {
  auto g = make_gaddag(words());
  ScrabbleEnv a = mid_game_env(g, 21);
  const int me = a.current_player();
  // b: same public state, different hidden state.
  ScrabbleEnv b = a;
  std::mt19937 other(999);
  b.determinize(me, other);

  std::mt19937 ra(7), rb(7);
  a.determinize(me, ra);
  b.determinize(me, rb);
  CHECK(a.rack(1 - me) == b.rack(1 - me));
}

// ── Search ───────────────────────────────────────────────────────────────────

TEST_CASE("search is blind to the opponent rack and the bag order", "[mcts][search]") {
  auto g = make_gaddag(words());
  ScrabbleEnv real = mid_game_env(g, 31);
  ScrabbleEnv other = real;
  std::mt19937 hide(4242);
  other.determinize(real.current_player(), hide);  // different hidden tiles
  REQUIRE(real.rack(real.current_player()) == other.rack(other.current_player()));

  MCTSConfig cfg;
  MCTSTree t1(cfg, 77), t2(cfg, 77);
  t1.set_root(real);
  t2.set_root(other);
  run(t1, 120);
  run(t2, 120);

  const int n = static_cast<int>(real.valid_moves().size()) + 1;
  std::vector<float> v1(n), v2(n);
  t1.root_visits(v1.data(), n);
  t2.root_visits(v2.data(), n);
  CHECK(v1 == v2);
  REQUIRE(t1.nodes().size() == t2.nodes().size());
  for (size_t i = 0; i < t1.nodes().size(); i++) {
    CHECK(t1.nodes()[i].visits == t2.nodes()[i].visits);
    CHECK(t1.nodes()[i].action == t2.nodes()[i].action);
  }
}

TEST_CASE("search invariants: visits, availability, children limit", "[mcts][search]") {
  auto g = make_gaddag(words());
  ScrabbleEnv env = mid_game_env(g, 41);
  MCTSConfig cfg;
  cfg.max_children = 8;
  MCTSTree tree(cfg, 3);
  tree.set_root(env);
  const int sims = 200;
  run(tree, sims);

  const auto& nodes = tree.nodes();
  CHECK(tree.root().visits == sims);

  // Root: at most K children, all legal in the real game; visits sum to sims - 1
  // (the first simulation evaluates the root itself).
  const int n = static_cast<int>(env.valid_moves().size()) + 1;
  int root_children = 0, child_visits = 0;
  for (int32_t c = tree.root().first_child; c != -1; c = nodes[c].next_sibling) {
    root_children++;
    child_visits += nodes[c].visits;
    CHECK(nodes[c].move_index >= 0);
    CHECK(nodes[c].move_index < n);
  }
  CHECK(root_children == std::min(cfg.max_children, n));
  CHECK(child_visits == sims - 1);

  std::vector<float> v(n);
  tree.root_visits(v.data(), n);
  CHECK(std::accumulate(v.begin(), v.end(), 0.0f) == static_cast<float>(sims - 1));

  // Every child was legal at least as often as it was visited.
  for (size_t i = 1; i < nodes.size(); i++) CHECK(nodes[i].available >= nodes[i].visits);

  // The search went below the root, and widening added opponent replies.
  bool deeper = false;
  for (int32_t c = tree.root().first_child; c != -1; c = nodes[c].next_sibling) {
    if (nodes[c].first_child != -1) deeper = true;
  }
  CHECK(deeper);
}

TEST_CASE("backup: a game-winning move gets a positive value", "[mcts][search]") {
  auto g = make_gaddag({"AT", "TA"});
  ScrabbleEnv env(g, 0);
  env.set_bag({});
  env.set_rack(0, {Letter::A, Letter::T});  // every move uses both tiles and ends the game
  env.set_rack(1, {Letter::E});             // no word with E: player 1 can only pass

  MCTSConfig cfg;
  cfg.dirichlet_epsilon = 0.0f;
  MCTSTree tree(cfg, 1);
  tree.set_root(env);

  std::vector<float> logits;
  for (int s = 0; s < 60; s++) {
    if (!tree.select_leaf()) continue;
    logits.assign(tree.pending_state().valid_moves().size() + 1, 0.0f);  // uniform
    tree.expand_and_backup(logits.data(), static_cast<int>(logits.size()), 0.0f);
  }

  const auto& nodes = tree.nodes();
  int32_t most = -1;
  float q_pass = 0.0f, q_move_min = 1.0f;
  for (int32_t c = tree.root().first_child; c != -1; c = nodes[c].next_sibling) {
    const auto& ch = nodes[c];
    REQUIRE(ch.visits > 0);
    const float q = ch.value_sum / static_cast<float>(ch.visits);
    if (ch.action.is_pass) {
      q_pass = q;
    } else {
      CHECK(q > 0.0f);  // the move ends the game with a lead
      q_move_min = std::min(q_move_min, q);
    }
    if (most == -1 || ch.visits > nodes[most].visits) most = c;
  }
  // A pass can still lead to a win later, but it is worth less than winning now.
  CHECK(q_pass < q_move_min);
  CHECK_FALSE(nodes[most].action.is_pass);
}

TEST_CASE("VectorizedMCTS batches one leaf per tree", "[mcts][vectorized]") {
  auto g = make_gaddag(words());
  constexpr int N = 3;
  VectorizedEnv vec(g, N, 5);
  vec.reset_all();

  VectorizedMCTS mcts(N, MCTSConfig{}, 9);
  mcts.set_roots(vec);
  const int sims = 25;
  std::vector<float> logits(static_cast<size_t>(N) * MAX_MOVES_PER_ENV, 0.0f);
  std::vector<float> values(N, 0.0f);
  for (int s = 0; s < sims; s++) {
    const int k = mcts.select_leaves();
    CHECK(k <= N);
    for (int j = 0; j < k; j++) {
      CHECK(mcts.leaf_num_moves_[j] >= 1);
      // pass is the last move of each leaf
      CHECK(mcts.leaf_coords_[(static_cast<size_t>(j) * MAX_MOVES_PER_ENV +
                               mcts.leaf_num_moves_[j] - 1) *
                              4] == -1);
    }
    mcts.expand_and_backup(logits.data(), values.data(), k);
  }
  mcts.compute_root_visits();
  for (int i = 0; i < N; i++) {
    const float* row = mcts.root_visits_.data() + static_cast<size_t>(i) * MAX_MOVES_PER_ENV;
    CHECK(std::accumulate(row, row + MAX_MOVES_PER_ENV, 0.0f) == static_cast<float>(sims - 1));
    for (int j = vec.num_moves_buf_[i]; j < MAX_MOVES_PER_ENV; j++) CHECK(row[j] == 0.0f);
  }
  CHECK_THROWS_AS(mcts.expand_and_backup(logits.data(), values.data(), 1), std::invalid_argument);
}
