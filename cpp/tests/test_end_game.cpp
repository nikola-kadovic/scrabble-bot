// End-of-game rack penalty (official rules):
//  - A player who goes out (empties the rack with the bag empty) gets the value of
//    the opponent's rack, and the opponent loses the same amount.
//  - When the game ends after six passes in a row, each player loses the value of
//    their own rack.
//  - A blank has a value of 0.

#include <catch2/catch_test_macros.hpp>
#include <numeric>
#include <string>
#include <vector>

#include "scrabble/env.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/vec_env.hpp"

using namespace scrabble;

namespace {

std::shared_ptr<Gaddag> make_gaddag(const std::vector<std::string>& words) {
  auto g = std::make_shared<Gaddag>();
  g->build_from_words(words);
  return g;
}

int rack_value(const std::vector<Letter>& rack) {
  int v = 0;
  for (Letter l : rack) v += get_letter_score(l);
  return v;
}

constexpr int PASS = MAX_MOVES_PER_ENV;

}  // namespace

TEST_CASE("End of game: going out takes the opponent's rack value", "[env][endgame]") {
  ScrabbleEnv env(make_gaddag({"AT", "TA"}), 0);
  env.set_bag({});
  env.set_rack(0, {Letter::A, Letter::T});  // every move uses both tiles
  env.set_rack(1, {Letter::Q, Letter::A});  // 10 + 1 = 11

  const auto moves = env.get_all_valid_moves_py();
  REQUIRE(moves.size() > 1);
  const int move_score = moves[0].score;

  auto r = env.step(0);
  REQUIRE(r.done);
  CHECK(env.player_scores()[0] == move_score + 11);
  CHECK(env.player_scores()[1] == -11);
  // The reward is the mover's own score change.
  CHECK(r.reward * 500.0f == static_cast<float>(move_score + 11));
}

TEST_CASE("End of game: a blank left on the rack is worth 0", "[env][endgame]") {
  ScrabbleEnv env(make_gaddag({"AT", "TA"}), 0);
  env.set_bag({});
  env.set_rack(0, {Letter::A, Letter::T});
  env.set_rack(1, {Letter::BLANK});

  const int move_score = env.get_all_valid_moves_py()[0].score;
  REQUIRE(env.step(0).done);
  CHECK(env.player_scores()[0] == move_score);
  CHECK(env.player_scores()[1] == 0);
}

TEST_CASE("End of game: six passes subtract each player's own rack", "[env][endgame]") {
  ScrabbleEnv env(make_gaddag({"AT", "TA"}), 0);
  env.set_rack(0, {Letter::Z, Letter::BLANK});  // 10 + 0
  env.set_rack(1, {Letter::E, Letter::E});      // 1 + 1

  ScrabbleEnv::StepResult r{};
  for (int i = 0; i < 6; i++) {
    r = env.step(PASS);
    CHECK(r.done == (i == 5));
  }
  CHECK(env.player_scores()[0] == -10);
  CHECK(env.player_scores()[1] == -2);
  // The sixth pass is player 1's: their own score change is -2.
  CHECK(r.reward * 500.0f == -2.0f);
}

TEST_CASE("End of game: no penalty before the game ends", "[env][endgame]") {
  ScrabbleEnv env(make_gaddag({"AT", "TA"}), 0);
  for (int i = 0; i < 5; i++) env.step(PASS);
  CHECK(env.player_scores()[0] == 0);
  CHECK(env.player_scores()[1] == 0);
}

TEST_CASE("VectorizedEnv keeps the final scores of a finished game", "[vec_env][endgame]") {
  auto g = make_gaddag({"AT", "TA"});
  constexpr int N = 2;
  VectorizedEnv vec(g, N, 7);
  vec.reset_all();

  // Passes do not change the racks, so the rack values now are the penalties.
  std::vector<int> penalty;
  for (int i = 0; i < N; i++) {
    penalty.push_back(rack_value(vec.env(i).rack(0)));
    penalty.push_back(rack_value(vec.env(i).rack(1)));
  }
  for (int step = 0; step < 6; step++) {
    for (int i = 0; i < N; i++) vec.action_buf_[i] = PASS;
    vec.step_all();
  }
  for (int i = 0; i < N; i++) {
    REQUIRE(vec.done_buf_[i] == 1);
    CHECK(vec.final_score_buf_[i * 2 + 0] == -penalty[i * 2 + 0]);
    CHECK(vec.final_score_buf_[i * 2 + 1] == -penalty[i * 2 + 1]);
    // The env itself has already started a new game.
    CHECK(vec.env(i).player_scores()[0] == 0);
  }
}
