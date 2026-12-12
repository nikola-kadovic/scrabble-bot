// Sort order of the move list (static value = score + leave) and the search's
// exploration bound (MCTSConfig::explore_bound).

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "scrabble/env.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/leave.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/mcts.hpp"
#include "scrabble/move.hpp"

using namespace scrabble;
using L = Letter;

namespace {

std::shared_ptr<Gaddag> make_gaddag(const std::vector<std::string>& words) {
  auto g = std::make_shared<Gaddag>();
  g->build_from_words(words);
  return g;
}

std::shared_ptr<Gaddag> dict() {
  static auto g = make_gaddag({"AA",  "AB",  "AD",  "AE",   "AT",   "BA",   "BE",   "DA",  "DE",
                               "ED",  "ET",  "TA",  "TE",   "ATE",  "EAT",  "TEA",  "ETA", "BAD",
                               "DAB", "BED", "DEB", "BET",  "TAB",  "BAT",  "SAT",  "SET", "TAD",
                               "AS",  "ES",  "SEA", "SEAT", "EATS", "TEAS", "BEAD", "BEAT"});
  return g;
}

float leave(const std::vector<Letter>& tiles, int bag = 50) {
  return leave_value(count_tiles(tiles), bag, TileCounts{});
}

std::vector<float> score_logits(const ScrabbleEnv& st) {
  const auto& moves = st.valid_moves();
  std::vector<float> logits(moves.size() + 1, 0.0f);
  for (size_t j = 0; j < moves.size(); j++) logits[j] = static_cast<float>(moves[j].score) / 10.0f;
  return logits;
}

void run(MCTSTree& tree, int sims, bool reverse_logits = false) {
  for (int s = 0; s < sims; s++) {
    if (!tree.select_leaf()) continue;
    auto logits = score_logits(tree.pending_state());
    if (reverse_logits) {
      // The network prefers the moves at the END of the sorted list.
      for (size_t j = 0; j < logits.size(); j++) logits[j] = static_cast<float>(j);
    }
    tree.expand_and_backup(logits.data(), static_cast<int>(logits.size()), 0.0f);
  }
}

}  // namespace

// ── Leave value ────────────────────────────────────────────────────────────

TEST_CASE("Leave: good tiles are worth more than bad tiles", "[leave]") {
  CHECK(leave({}) == 0.0f);
  CHECK(leave({L::BLANK}) > leave({L::S}));
  CHECK(leave({L::S}) > leave({L::E}));
  CHECK(leave({L::E}) > leave({L::V}));
  CHECK(leave({L::Q}) < leave({L::V}));
  CHECK(leave({L::Q, L::U}) > leave({L::Q}) + leave({L::U}));  // a U helps a Q
  CHECK(leave({L::I, L::I}) < 2.0f * leave({L::I}));           // duplicates cost
  CHECK(leave({L::A, L::E, L::I, L::O, L::U}) <
        leave({L::A}) + leave({L::E}) + leave({L::I}) + leave({L::O}) + leave({L::U}));
}

TEST_CASE("Leave: endgame values come from face value", "[leave]") {
  TileCounts opp = count_tiles({L::Z, L::A});                           // 11 points
  CHECK(leave_value(count_tiles({}), 0, opp) == 22.0f);                 // going out
  CHECK(leave_value(count_tiles({L::X, L::BLANK}), 0, opp) == -16.0f);  // X = 8, blank = 0
}

// ── Sort order ─────────────────────────────────────────────────────────────

TEST_CASE("Move list is sorted by score + leave, best first", "[env][order]") {
  ScrabbleEnv env(dict(), 3);
  env.set_rack(0, {L::B, L::E, L::A, L::D, L::S, L::T, L::Q});
  const auto& moves = env.valid_moves();
  const auto& values = env.static_values();
  REQUIRE(values.size() == moves.size());
  REQUIRE(moves.size() > 10);
  for (size_t i = 1; i < values.size(); i++) CHECK(values[i - 1] >= values[i]);

  // Each value is the move's score plus the value of the tiles it keeps.
  const auto unseen = env.unseen_counts(0);
  for (size_t i = 0; i < moves.size(); i++) {
    std::vector<Letter> kept = env.rack(0);
    if (moves[i].is_exchange()) {
      for (Letter t : moves[i].letters) kept.erase(std::find(kept.begin(), kept.end(), t));
    } else {
      // First move: every tile is new.
      for (size_t k = 0; k < moves[i].letters.size(); k++) {
        const Letter t = moves[i].is_blank[k] ? L::BLANK : moves[i].letters[k];
        kept.erase(std::find(kept.begin(), kept.end(), t));
      }
    }
    const float expect = static_cast<float>(moves[i].score) +
                         leave_value(count_tiles(kept), env.bag_remaining(), unseen);
    CHECK(values[i] == Catch::Approx(expect));
  }

  // Keeping the Q is bad: of the single-tile exchanges, giving back the Q ranks first.
  int first_single = -1;
  for (size_t i = 0; i < moves.size() && first_single < 0; i++)
    if (moves[i].is_exchange() && moves[i].letters.size() == 1) first_single = static_cast<int>(i);
  REQUIRE(first_single >= 0);
  CHECK(moves[first_single].letters[0] == L::Q);
}

TEST_CASE("Sort order keeps every move and is deterministic", "[env][order]") {
  ScrabbleEnv a(dict(), 4);
  a.set_rack(0, {L::B, L::E, L::A, L::D, L::S, L::T, L::E});
  ScrabbleEnv b = a;
  b.drop_move_cache();

  auto key = [](const Move& m) {
    std::string k = std::to_string(m.start.row) + "," + std::to_string(m.start.col) + "," +
                    std::to_string(m.end.row) + "," + std::to_string(m.end.col) + ":";
    for (size_t i = 0; i < m.letters.size(); i++)
      k += static_cast<char>('A' + static_cast<int>(m.letters[i])) +
           std::string(m.is_blank[i] ? "?" : "");
    return k;
  };
  std::vector<std::string> ka, kb;
  for (const auto& m : a.valid_moves()) ka.push_back(key(m));
  for (const auto& m : b.valid_moves()) kb.push_back(key(m));
  CHECK(ka == kb);  // same order every time

  // Same set as the generator plus the exchanges.
  std::multiset<std::string> expect;
  for (const auto& m : Board(dict()).get_all_valid_moves(a.rack(0))) expect.insert(key(m));
  int exchanges = 0;
  for (const auto& m : a.valid_moves()) exchanges += m.is_exchange() ? 1 : 0;
  CHECK(exchanges == 2 * 2 * 2 * 2 * 2 * 3 - 1);  // B,A,D,S,T once; E twice
  std::multiset<std::string> got;
  for (const auto& m : a.valid_moves())
    if (m.is_placement()) got.insert(key(m));
  CHECK(got == expect);
}

// ── Exploration bound ──────────────────────────────────────────────────────

TEST_CASE("Explore bound: root children are the first B moves and the pass", "[mcts][bound]") {
  ScrabbleEnv env(dict(), 5);
  env.set_rack(0, {L::B, L::E, L::A, L::D, L::S, L::T, L::E});
  const int n_regular = static_cast<int>(env.valid_moves().size());
  REQUIRE(n_regular > 20);

  MCTSConfig cfg;
  cfg.explore_bound = 5;
  cfg.dirichlet_epsilon = 0.0f;
  MCTSTree tree(cfg, 1);
  tree.set_root(env);
  run(tree, 1);  // expands the root

  std::set<int> idx;
  float prior_sum = 0.0f;
  for (int32_t c = tree.root().first_child; c != -1; c = tree.nodes()[c].next_sibling) {
    idx.insert(tree.nodes()[c].move_index);
    prior_sum += tree.nodes()[c].prior;
  }
  CHECK(idx == std::set<int>{0, 1, 2, 3, 4, n_regular});  // n_regular = the pass
  CHECK(prior_sum == Catch::Approx(1.0f));
}

TEST_CASE("Explore bound: logits past the bound are ignored", "[mcts][bound]") {
  ScrabbleEnv env(dict(), 5);
  env.set_rack(0, {L::B, L::E, L::A, L::D, L::S, L::T, L::E});
  const int n_regular = static_cast<int>(env.valid_moves().size());

  MCTSConfig cfg;
  cfg.explore_bound = 8;
  MCTSTree tree(cfg, 2);
  tree.set_root(env);
  run(tree, 200, /*reverse_logits=*/true);

  std::vector<float> visits(n_regular + 1);
  tree.root_visits(visits.data(), n_regular + 1);
  for (int j = 8; j < n_regular; j++) CHECK(visits[j] == 0.0f);

  // Every child anywhere in the tree is a pass or one of the first B moves of
  // the list in its own sample.
  for (size_t i = 1; i < tree.nodes().size(); i++) {
    const auto& nd = tree.nodes()[i];
    CHECK((nd.action.is_pass || nd.move_index < 8));
  }
}

TEST_CASE("Explore bound: 0 means no bound", "[mcts][bound]") {
  ScrabbleEnv env(dict(), 5);
  env.set_rack(0, {L::B, L::E, L::A, L::D, L::S, L::T, L::E});
  const int n_regular = static_cast<int>(env.valid_moves().size());
  MCTSConfig cfg;
  cfg.explore_bound = 0;
  cfg.max_children = 100000;
  MCTSTree tree(cfg, 3);
  tree.set_root(env);
  run(tree, 1);
  int children = 0;
  for (int32_t c = tree.root().first_child; c != -1; c = tree.nodes()[c].next_sibling) children++;
  CHECK(children == n_regular + 1);

  cfg.explore_bound = -1;
  CHECK_THROWS_AS(MCTSTree(cfg, 0), std::invalid_argument);
}
