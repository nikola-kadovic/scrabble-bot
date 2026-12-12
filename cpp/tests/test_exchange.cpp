// Tile exchange and the public-information block of the observation.
//  - An exchange is legal when the bag holds at least 7 tiles. The player gives back
//    1 to 7 rack tiles, draws as many, and the given-back tiles go into the bag.
//  - An exchange scores 0 and counts as a scoreless turn (like a pass).
//  - The observation shows what a real player can know: the unseen tiles, the bag
//    size, the opponent's rack size and score, and the opponent's last action.

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "scrabble/env.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/mcts.hpp"
#include "scrabble/move.hpp"
#include "scrabble/vec_env.hpp"

using namespace scrabble;

namespace {

std::shared_ptr<Gaddag> make_gaddag(const std::vector<std::string>& words) {
  auto g = std::make_shared<Gaddag>();
  g->build_from_words(words);
  return g;
}

std::shared_ptr<Gaddag> small_dict() {
  return make_gaddag({"AT",  "TA",  "ATE", "EAT", "TEA", "ETA", "ET", "TE", "AB", "BA", "BAD",
                      "DAB", "CAB", "FAD", "FAB", "BE",  "BED", "DE", "ED", "FE", "FED"});
}

std::vector<Letter> sorted(std::vector<Letter> v) {
  std::sort(v.begin(), v.end());
  return v;
}

// Official tile counts, A..Z then blank.
constexpr std::array<int, 27> FULL_SET = {9, 2, 2, 4, 12, 2, 3, 2, 9, 1, 1, 4, 2, 6,
                                          8, 2, 1, 6, 4,  6, 4, 2, 2, 1, 2, 1, 2};

std::vector<Letter> bag_contents(const ScrabbleEnv& env) {
  // The bag is the full set minus both racks and the board.
  std::array<int, 27> c = FULL_SET;
  for (int p = 0; p < 2; p++)
    for (Letter l : env.rack(p)) c[static_cast<uint8_t>(l)]--;
  for (int r = 0; r < BOARD_ROWS; r++)
    for (int col = 0; col < BOARD_COLS; col++) {
      const Letter l = env.board().board[r][col];
      if (l == Letter::BLANK) continue;
      c[env.board().blank_tiles[r][col] ? 26 : static_cast<uint8_t>(l)]--;
    }
  std::vector<Letter> out;
  for (int i = 0; i < 27; i++)
    for (int k = 0; k < c[i]; k++) out.push_back(static_cast<Letter>(i));
  return out;
}

// Give player 0 `rack`, and put the tiles that were on it back into the bag, so that
// the 100 tiles stay conserved.
void give_rack(ScrabbleEnv& env, const std::vector<Letter>& rack) {
  env.set_rack(0, rack);
  std::vector<Letter> bag = bag_contents(env);
  std::shuffle(bag.begin(), bag.end(), std::mt19937(7));
  env.set_bag(bag);
}

std::vector<Move> exchanges_of(const std::vector<Move>& moves) {
  std::vector<Move> out;
  for (const auto& m : moves)
    if (m.is_exchange()) out.push_back(m);
  return out;
}

std::vector<float> observe(const ScrabbleEnv& env) {
  std::vector<float> obs(OBS_DIM, -1.0f);
  env.fill_observation(obs.data());
  return obs;
}

const Move& first_placement(const std::vector<Move>& moves) {
  for (const auto& m : moves)
    if (m.is_placement()) return m;
  FAIL("no placement");
  return moves.front();
}

}  // namespace

// ── Move list ──────────────────────────────────────────────────────────────

TEST_CASE("Exchange: one move per distinct set of rack tiles", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  using L = Letter;
  give_rack(env, {L::A, L::A, L::B, L::C, L::D, L::E, L::F});
  const auto ex = exchanges_of(env.get_all_valid_moves_py());
  // A: 0..2 copies, five other letters 0..1 each, minus the empty set.
  CHECK(ex.size() == 3 * 32 - 1);

  std::set<std::vector<Letter>> seen;
  for (const auto& m : ex) {
    CHECK(m.score == 0);
    CHECK(!m.letters.empty());
    CHECK(m.letters.size() <= 7);
    CHECK(seen.insert(sorted(m.letters)).second);  // no duplicates
  }
}

TEST_CASE("Exchange: not offered when the bag holds fewer than 7 tiles", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  std::vector<Letter> bag = bag_contents(env);
  bag.resize(6);
  env.set_bag(bag);
  CHECK(exchanges_of(env.get_all_valid_moves_py()).empty());
  CHECK_THROWS_AS(env.step_exchange({env.rack(0)[0]}), std::logic_error);

  bag = bag_contents(env);
  bag.resize(7);
  env.set_bag(bag);
  CHECK(!exchanges_of(env.get_all_valid_moves_py()).empty());
}

TEST_CASE("Exchange: buffer encoding and order", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  give_rack(env, {Letter::A, Letter::BLANK});

  constexpr int MAX = MAX_MOVES_PER_ENV;
  std::vector<int8_t> coords(MAX * 4);
  std::vector<uint8_t> lets(MAX * 7), blank(MAX * 7);
  std::vector<int16_t> scores(MAX);
  const int n = env.get_valid_moves(coords.data(), lets.data(), blank.data(), scores.data(), MAX);
  const auto py = env.get_all_valid_moves_py();
  REQUIRE(static_cast<int>(py.size()) == n);

  // Placements, then exactly 3 exchanges ({A}, {?}, {A?}), then the pass.
  int first_ex = -1;
  for (int i = 0; i < n && first_ex < 0; i++)
    if (coords[i * 4] == Move::EXCHANGE_ROW) first_ex = i;
  REQUIRE(first_ex > 0);
  CHECK(n - 1 - first_ex == 3);
  for (int i = 0; i < first_ex; i++) CHECK(coords[i * 4] >= 0);
  CHECK(coords[(n - 1) * 4] == Move::PASS_ROW);

  std::set<std::multiset<int>> sets;
  for (int i = first_ex; i < n - 1; i++) {
    for (int k = 0; k < 4; k++) CHECK(coords[i * 4 + k] == Move::EXCHANGE_ROW);
    CHECK(scores[i] == 0);
    CHECK(py[i].is_exchange());
    std::multiset<int> s;
    for (int k = 0; k < 7; k++) {
      const int l = lets[i * 7 + k];
      if (k < static_cast<int>(py[i].letters.size())) {
        CHECK(l == static_cast<int>(py[i].letters[k]));
        CHECK(blank[i * 7 + k] == (l == 26 ? 1 : 0));
        s.insert(l);
      } else {
        CHECK(l == 26);
        CHECK(blank[i * 7 + k] == 0);
      }
    }
    sets.insert(s);
  }
  CHECK(sets == std::set<std::multiset<int>>{{0}, {26}, {0, 26}});
}

// ── Stepping ───────────────────────────────────────────────────────────────

TEST_CASE("Exchange: conserves tiles, scores 0 and is a scoreless turn", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 5);
  const auto rack_before = env.rack(0);
  const int bag_before = env.bag_remaining();
  const auto scores_before = env.player_scores();
  std::vector<Letter> all_before = env.rack(0);
  const auto bag0 = bag_contents(env);
  all_before.insert(all_before.end(), bag0.begin(), bag0.end());

  const std::vector<Letter> give = {rack_before[0], rack_before[3], rack_before[6]};
  const auto r = env.step_exchange(give);

  CHECK(r.reward == 0.0f);
  CHECK(!r.done);
  CHECK(env.player_scores() == scores_before);
  CHECK(env.rack(0).size() == 7);
  CHECK(env.bag_remaining() == bag_before);
  CHECK(env.consecutive_passes() == 1);
  CHECK(env.current_player() == 1);
  CHECK(env.last_action(0) == LastAction::EXCHANGE);
  CHECK(env.last_action_tiles(0) == 3);

  // The kept tiles are still on the rack.
  std::vector<Letter> kept = rack_before;
  for (Letter t : give) kept.erase(std::find(kept.begin(), kept.end(), t));
  std::vector<Letter> now = env.rack(0);
  for (Letter t : kept) {
    auto it = std::find(now.begin(), now.end(), t);
    REQUIRE(it != now.end());
    now.erase(it);
  }
  // Rack + bag hold the same tiles as before.
  std::vector<Letter> all_after = env.rack(0);
  const auto bag1 = bag_contents(env);
  all_after.insert(all_after.end(), bag1.begin(), bag1.end());
  CHECK(sorted(all_after) == sorted(all_before));
}

TEST_CASE("Exchange: step(i) on an exchange entry exchanges", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 2);
  const auto moves = env.get_all_valid_moves_py();
  const auto it =
      std::find_if(moves.begin(), moves.end(), [](const Move& m) { return m.is_exchange(); });
  REQUIRE(it != moves.end());
  env.step(static_cast<int>(it - moves.begin()));
  CHECK(env.last_action(0) == LastAction::EXCHANGE);
  CHECK(env.last_action_tiles(0) == static_cast<int>(it->letters.size()));
  CHECK(env.consecutive_passes() == 1);
}

TEST_CASE("Exchange: bad requests are rejected", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  give_rack(env, {Letter::A, Letter::B, Letter::C, Letter::D, Letter::E, Letter::F, Letter::A});
  CHECK_THROWS_AS(env.step_exchange({}), std::invalid_argument);
  CHECK_THROWS_AS(env.step_exchange({Letter::Z}), std::invalid_argument);
  CHECK_THROWS_AS(env.step_exchange({Letter::B, Letter::B}), std::invalid_argument);
  CHECK(env.rack(0).size() == 7);  // nothing changed
  CHECK(env.current_player() == 0);
}

TEST_CASE("Exchange: six scoreless turns of exchanges and passes end the game",
          "[env][exchange][endgame]") {
  ScrabbleEnv env(small_dict(), 9);
  for (int t = 0; t < 5; t++) {
    const auto r =
        (t % 2 == 0) ? env.step_exchange({env.rack(env.current_player())[0]}) : env.step_pass();
    CHECK(!r.done);
  }
  const int p = env.current_player();
  const auto r = env.step_exchange({env.rack(p)[1]});
  CHECK(r.done);
  // The sixth turn is the exchange; the mover then loses the value of the new rack.
  int own_after = 0;
  for (Letter l : env.rack(p)) own_after += get_letter_score(l);
  CHECK(env.player_scores()[p] == -own_after);
  CHECK(r.reward * 500.0f == static_cast<float>(-own_after));
}

TEST_CASE("Exchange: a placement resets the scoreless counter", "[env][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  give_rack(env, {Letter::A, Letter::T, Letter::E, Letter::B, Letter::D, Letter::F, Letter::C});
  env.step_exchange({Letter::C});  // player 0
  CHECK(env.consecutive_passes() == 1);
  env.step_pass();  // player 1
  CHECK(env.consecutive_passes() == 2);
  const auto moves = env.get_all_valid_moves_py();
  env.play(first_placement(moves));
  CHECK(env.consecutive_passes() == 0);
}

// ── Observation: public information ────────────────────────────────────────

TEST_CASE("Observation: unseen counts are the full set minus board and own rack", "[env][obs]") {
  ScrabbleEnv env(small_dict(), 4);
  give_rack(env, {Letter::A, Letter::T, Letter::E, Letter::BLANK, Letter::D, Letter::B, Letter::E});
  // Play a move with the blank so that a blank is on the board.
  const auto moves = env.get_all_valid_moves_py();
  const auto it = std::find_if(moves.begin(), moves.end(), [](const Move& m) {
    return m.is_placement() &&
           std::find(m.is_blank.begin(), m.is_blank.end(), true) != m.is_blank.end();
  });
  REQUIRE(it != moves.end());
  env.play(*it);

  for (int me = 0; me < 2; me++) {
    const int opp = 1 - me;
    const auto unseen = env.unseen_counts(me);
    // Unseen = bag + opponent rack, exactly.
    std::array<int, 27> expect{};
    for (Letter l : bag_contents(env)) expect[static_cast<uint8_t>(l)]++;
    for (Letter l : env.rack(opp)) expect[static_cast<uint8_t>(l)]++;
    CHECK(unseen == expect);
  }

  // The observation shows the view of the player to move.
  const int me = env.current_player();
  const auto obs = observe(env);
  const auto unseen = env.unseen_counts(me);
  for (int i = 0; i < 27; i++)
    CHECK(obs[OBS_PUBLIC_OFFSET + i] == static_cast<float>(unseen[i]) / 12.0f);
}

TEST_CASE("Observation: sizes, scores and flags from the mover's view", "[env][obs]") {
  ScrabbleEnv env(small_dict(), 6);
  give_rack(env, {Letter::A, Letter::T, Letter::E, Letter::B, Letter::D, Letter::F, Letter::C});
  auto obs = observe(env);
  CHECK(obs[OBS_PUBLIC_OFFSET + 27] == static_cast<float>(env.bag_remaining()) / 86.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 28] == 1.0f);  // opponent holds 7 tiles
  CHECK(obs[OBS_PUBLIC_OFFSET + 29] == 1.0f);  // exchange allowed
  CHECK(obs[OBS_PUBLIC_OFFSET + 32] == 1.0f);  // opponent's last action: none
  for (int k = 33; k < 37; k++) CHECK(obs[OBS_PUBLIC_OFFSET + k] == 0.0f);

  // Player 0 plays; now player 1 sees player 0's score as the opponent score.
  const auto moves = env.get_all_valid_moves_py();
  const Move& m = first_placement(moves);
  const int new_tiles = static_cast<int>(m.letters.size());  // first move: every tile is new
  env.play(m);
  obs = observe(env);
  CHECK(obs[OBS_PUBLIC_OFFSET + 30] == 0.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 31] == static_cast<float>(env.player_scores()[0]) / 500.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 33] == 1.0f);  // placement
  CHECK(obs[OBS_PUBLIC_OFFSET + 32] == 0.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 36] == static_cast<float>(new_tiles) / 7.0f);

  // Player 1 exchanges two tiles; player 0 sees it.
  env.step_exchange({env.rack(1)[0], env.rack(1)[1]});
  obs = observe(env);
  CHECK(obs[OBS_PUBLIC_OFFSET + 34] == 1.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 36] == 2.0f / 7.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 30] == static_cast<float>(env.player_scores()[0]) / 500.0f);

  // Player 0 passes; player 1 sees it.
  env.step_pass();
  obs = observe(env);
  CHECK(obs[OBS_PUBLIC_OFFSET + 35] == 1.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 36] == 0.0f);

  // A short bag: exchange flag off.
  std::vector<Letter> bag = bag_contents(env);
  bag.resize(3);
  env.set_bag(bag);
  obs = observe(env);
  CHECK(obs[OBS_PUBLIC_OFFSET + 29] == 0.0f);
  CHECK(obs[OBS_PUBLIC_OFFSET + 27] == 3.0f / 86.0f);
}

TEST_CASE("Observation: hidden tiles do not change it", "[env][obs][determinize]") {
  ScrabbleEnv env(small_dict(), 8);
  give_rack(env, {Letter::A, Letter::T, Letter::E, Letter::B, Letter::D, Letter::F, Letter::C});
  env.play(first_placement(env.get_all_valid_moves_py()));
  env.step_exchange({env.rack(1)[0]});
  const int me = env.current_player();
  const auto obs = observe(env);
  for (uint32_t s = 0; s < 10; s++) {
    ScrabbleEnv d = env;
    std::mt19937 rng(s);
    d.determinize(me, rng);
    CHECK(observe(d) == obs);
  }
}

// ── Search ─────────────────────────────────────────────────────────────────

TEST_CASE("Exchange: Action round-trips exchanges, blanks included", "[mcts][exchange]") {
  ScrabbleEnv env(small_dict(), 0);
  give_rack(env, {Letter::A, Letter::BLANK, Letter::BLANK, Letter::E});
  const auto moves = env.get_all_valid_moves_py();
  int n_ex = 0;
  std::set<std::vector<Letter>> keys;
  for (const auto& m : moves) {
    if (!m.is_exchange()) continue;
    n_ex++;
    const Action a = action_from_move(env.board(), m);
    CHECK(a.is_exchange == 1);
    CHECK(a.is_pass == 0);
    CHECK(rack_can_play(env.rack(0), a));
    const Move back = move_from_action(env.board(), a);
    CHECK(back.is_exchange());
    CHECK(sorted(back.letters) == sorted(m.letters));
    keys.insert(sorted(back.letters));
  }
  CHECK(n_ex == 3 * 2 * 2 - 1);
  CHECK(static_cast<int>(keys.size()) == n_ex);

  // Two blanks are needed to give back two blanks.
  Action two_blanks = action_from_move(env.board(), Move::exchange({Letter::BLANK, Letter::BLANK}));
  CHECK(rack_can_play({Letter::BLANK, Letter::A}, two_blanks) == false);
  CHECK(rack_can_play({Letter::BLANK, Letter::BLANK}, two_blanks) == true);
}

TEST_CASE("Exchange: the search can select and replay exchanges", "[mcts][exchange]") {
  // Dictionary with no word for this rack: every move is an exchange or the pass.
  ScrabbleEnv env(make_gaddag({"ZZZ"}), 0);
  give_rack(env, {Letter::Q, Letter::Q, Letter::V, Letter::V, Letter::W, Letter::W, Letter::X});
  MCTSTree tree(MCTSConfig{}, 1);
  tree.set_root(env);
  for (int s = 0; s < 64; s++) {
    if (tree.select_leaf()) {
      const int n = static_cast<int>(tree.pending_state().get_all_valid_moves_py().size());
      std::vector<float> logits(n, 0.0f);
      tree.expand_and_backup(logits.data(), n, 0.0f);
    }
  }
  const int n = static_cast<int>(env.get_all_valid_moves_py().size());
  std::vector<float> visits(n, 0.0f);
  tree.root_visits(visits.data(), n);
  float exchange_visits = 0.0f;
  for (int i = 0; i + 1 < n; i++) exchange_visits += visits[i];
  CHECK(exchange_visits > 0.0f);
}
