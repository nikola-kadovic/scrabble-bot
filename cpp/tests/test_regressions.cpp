// Regression tests for scoring, blank-tile, move-generation and pass-action bugs.
//
// Every test in this file failed before the matching fix.

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "scrabble/board.hpp"
#include "scrabble/env.hpp"
#include "scrabble/gaddag.hpp"
#include "scrabble/letter.hpp"
#include "scrabble/move.hpp"
#include "scrabble/point.hpp"
#include "scrabble/vec_env.hpp"

using namespace scrabble;

namespace {

std::shared_ptr<Gaddag> make_gaddag(const std::vector<std::string>& words) {
  auto g = std::make_shared<Gaddag>();
  g->build_from_words(words);
  return g;
}

std::vector<Letter> letters(const std::string& s) {
  std::vector<Letter> out;
  for (char ch : s) out.push_back(char_to_letter(ch));
  return out;
}

std::string word_of(const Move& m) {
  std::string w;
  for (Letter l : m.letters) w += letter_to_char(l);
  return w;
}

bool is_vertical(const Move& m) { return m.start.col == m.end.col && m.start.row != m.end.row; }

bool in_bounds(int r, int c) { return r >= 0 && r < BOARD_ROWS && c >= 0 && c < BOARD_COLS; }

bool occupied(const Board& b, int r, int c) {
  return in_bounds(r, c) && b.board[r][c] != Letter::BLANK;
}

int tile_value(const Board& b, int r, int c) {
  return b.blank_tiles[r][c] ? 0 : get_letter_score(b.board[r][c]);
}

// Reference scorer, written separately from Board::calculate_score, that follows
// the official rules:
//  - every tile in the main word counts, but premium squares apply only to new tiles;
//  - each new tile with perpendicular neighbours forms ONE cross-word (both sides);
//  - blank tiles score 0, on the board and when played;
//  - the 50-point bonus is for playing all 7 tiles, whatever the word length.
int reference_score(const Board& b, const Move& m) {
  const bool vert = is_vertical(m);
  const int dr = vert ? 1 : 0, dc = vert ? 0 : 1;  // main direction
  const int pr = dc, pc = dr;                      // perpendicular direction
  int main_sum = 0, word_mult = 1, cross_total = 0, played = 0;
  for (int k = 0; k < static_cast<int>(m.letters.size()); k++) {
    const int r = m.start.row + k * dr, c = m.start.col + k * dc;
    if (occupied(b, r, c)) {
      main_sum += tile_value(b, r, c);
      continue;
    }
    played++;
    const int value = m.is_blank[k] ? 0 : get_letter_score(m.letters[k]);
    int lm = 1, wm = 1;
    switch (b.square_types[r][c]) {
      case SquareType::DOUBLE_LETTER:
        lm = 2;
        break;
      case SquareType::TRIPLE_LETTER:
        lm = 3;
        break;
      case SquareType::DOUBLE_WORD:
        wm = 2;
        break;
      case SquareType::TRIPLE_WORD:
        wm = 3;
        break;
      default:
        break;
    }
    main_sum += value * lm;
    word_mult *= wm;

    int cross_sum = 0;
    bool has_cross = false;
    for (int y = r - pr, x = c - pc; occupied(b, y, x); y -= pr, x -= pc) {
      cross_sum += tile_value(b, y, x);
      has_cross = true;
    }
    for (int y = r + pr, x = c + pc; occupied(b, y, x); y += pr, x += pc) {
      cross_sum += tile_value(b, y, x);
      has_cross = true;
    }
    if (has_cross) cross_total += (cross_sum + value * lm) * wm;
  }
  return main_sum * word_mult + cross_total + (played == 7 ? 50 : 0);
}

// Key that identifies one move: start, direction, word, and which positions are blanks.
using MoveKey = std::tuple<int, int, bool, std::string, std::vector<bool>>;

MoveKey key_of(const Move& m) {
  return {m.start.row, m.start.col, is_vertical(m), word_of(m), m.is_blank};
}

// Brute-force move enumerator. It tries every dictionary word at every square in
// both directions, and every legal way to use blanks for the new tiles.
std::set<MoveKey> brute_force_moves(const Board& b, const std::vector<std::string>& words,
                                    const std::vector<Letter>& rack) {
  const std::unordered_set<std::string> dict(words.begin(), words.end());
  std::map<Letter, int> rack_count;
  int blanks = 0;
  for (Letter l : rack) {
    if (l == Letter::BLANK)
      blanks++;
    else
      rack_count[l]++;
  }
  bool board_empty = true;
  for (int r = 0; r < BOARD_ROWS; r++)
    for (int c = 0; c < BOARD_COLS; c++)
      if (occupied(b, r, c)) board_empty = false;

  std::set<MoveKey> result;
  for (const auto& word : words) {
    const int len = static_cast<int>(word.size());
    for (int vert = 0; vert < 2; vert++) {
      const int dr = vert ? 1 : 0, dc = vert ? 0 : 1;
      const int pr = dc, pc = dr;
      for (int sr = 0; sr < BOARD_ROWS; sr++) {
        for (int sc = 0; sc < BOARD_COLS; sc++) {
          const int er = sr + dr * (len - 1), ec = sc + dc * (len - 1);
          if (!in_bounds(er, ec)) continue;
          // The word must not continue into tiles before its start or after its end.
          if (occupied(b, sr - dr, sc - dc) || occupied(b, er + dr, ec + dc)) continue;

          bool ok = true, uses_existing = false, touches = false, covers_center = false;
          std::vector<int> new_positions;
          for (int k = 0; k < len && ok; k++) {
            const int r = sr + k * dr, c = sc + k * dc;
            if (r == 7 && c == 7) covers_center = true;
            if (occupied(b, r, c)) {
              if (letter_to_char(b.board[r][c]) != word[k]) ok = false;
              uses_existing = true;
              continue;
            }
            new_positions.push_back(k);
            // Cross-word through the new tile.
            std::string cross;
            int y = r, x = c;
            while (occupied(b, y - pr, x - pc)) {
              y -= pr;
              x -= pc;
            }
            for (; in_bounds(y, x) && (occupied(b, y, x) || (y == r && x == c)); y += pr, x += pc) {
              cross += (y == r && x == c) ? word[k] : letter_to_char(b.board[y][x]);
            }
            if (cross.size() > 1) {
              touches = true;
              if (!dict.count(cross)) ok = false;
            }
          }
          if (!ok || new_positions.empty()) continue;
          if (board_empty ? !covers_center : !(uses_existing || touches)) continue;
          if (static_cast<int>(new_positions.size()) > static_cast<int>(rack.size())) continue;

          // Every subset of the new positions may be played with blanks.
          const int n_new = static_cast<int>(new_positions.size());
          for (int mask = 0; mask < (1 << n_new); mask++) {
            if (__builtin_popcount(mask) > blanks) continue;
            std::map<Letter, int> need;
            std::vector<bool> is_blank(len, false);
            for (int j = 0; j < n_new; j++) {
              if (mask & (1 << j))
                is_blank[new_positions[j]] = true;
              else
                need[char_to_letter(word[new_positions[j]])]++;
            }
            bool have = true;
            for (auto [l, n] : need)
              if (rack_count[l] < n) have = false;
            if (have) result.insert({sr, sc, vert == 1, word, is_blank});
          }
        }
      }
    }
  }
  return result;
}

// Compare the generator with the brute-force enumerator and the reference scorer.
void check_generator(const Board& b, const std::vector<std::string>& words,
                     const std::vector<Letter>& rack) {
  const auto moves = b.get_all_valid_moves(rack);
  std::set<MoveKey> generated;
  for (const auto& m : moves) {
    const bool inserted = generated.insert(key_of(m)).second;
    CHECK(inserted);  // no duplicate moves
    CHECK(m.score == reference_score(b, m));
  }
  const auto expected = brute_force_moves(b, words, rack);
  for (const auto& k : expected) {
    if (!generated.count(k)) {
      UNSCOPED_INFO("missing move: " << std::get<3>(k) << " at (" << std::get<0>(k) << ","
                                     << std::get<1>(k) << ") "
                                     << (std::get<2>(k) ? "vertical" : "horizontal"));
    }
  }
  for (const auto& k : generated) {
    if (!expected.count(k)) {
      UNSCOPED_INFO("unexpected move: " << std::get<3>(k) << " at (" << std::get<0>(k) << ","
                                        << std::get<1>(k) << ") "
                                        << (std::get<2>(k) ? "vertical" : "horizontal"));
    }
  }
  CHECK(generated == expected);
}

const std::vector<std::string>& small_dictionary() {
  static const std::vector<std::string> words = {
      "AA",    "AB",    "AD",    "AE",    "AH",    "AI",    "AN",    "AR",    "AS",   "AT",
      "BA",    "BE",    "BI",    "BO",    "EH",    "EN",    "ER",    "ES",    "ET",   "HA",
      "HE",    "HI",    "HO",    "IN",    "IS",    "IT",    "NA",    "NE",    "NO",   "OE",
      "OH",    "ON",    "OR",    "OS",    "RE",    "SH",    "SI",    "SO",    "TA",   "TE",
      "TI",    "TO",    "ABS",   "ACE",   "ACT",   "ARE",   "ATE",   "BAT",   "BEE",  "BET",
      "CAB",   "CAT",   "EAR",   "EAT",   "ERA",   "ETA",   "HAT",   "HER",   "HIT",  "HOT",
      "ITS",   "NET",   "NOT",   "ORE",   "RAT",   "ROE",   "SAT",   "SEA",   "SET",  "SIT",
      "TAB",   "TAN",   "TEA",   "TEN",   "THE",   "TIE",   "TOE",   "TON",   "ABET", "ACES",
      "BEAT",  "BETS",  "CABS",  "CATS",  "EAST",  "EATS",  "HATE",  "HEAR",  "HEAT", "NEST",
      "NOTE",  "RATE",  "REST",  "SATE",  "SEAT",  "STAB",  "TEAR",  "TEAS",  "TONE", "BEAST",
      "BEATS", "HEART", "NOTES", "RATES", "STARE", "STONE", "TEARS", "THOSE", "TONES"};
  return words;
}

}  // namespace

// ── Bug 1: tiles already on the board must count in the main word ─────────

TEST_CASE("Regression: ACES after ACE scores every tile (6)", "[regression][scoring]") {
  Board b(make_gaddag({}));
  b.place_word(letters("ACE"), Point{7, 5}, Point{7, 7});
  CHECK(b.place_word(letters("ACES"), Point{7, 5}, Point{7, 8}) == 6);
}

// ── Bug 2: the bingo bonus depends on tiles played, not on word length ─────

TEST_CASE("Regression: 7-letter word with 1 board tile gets no bingo", "[regression][scoring]") {
  Board b(make_gaddag({}));
  b.place_word(letters("A"), Point{7, 7}, Point{7, 7});
  // B3 C3 D2 A1(existing) E1 F4 G2 on DEFAULT squares, 6 tiles played → 16.
  CHECK(b.place_word(letters("BCDAEFG"), Point{7, 4}, Point{7, 10}) == 16);
}

TEST_CASE("Regression: 8-letter word using all 7 rack tiles gets bingo", "[regression][scoring]") {
  Board b(make_gaddag({}));
  b.place_word(letters("A"), Point{7, 7}, Point{7, 7});
  // A1(existing) B3 C3 D2 E1(DLS→2) F4 G2 H4(TWS ×3): 21 × 3 = 63, + 50 bingo = 113.
  CHECK(b.place_word(letters("ABCDEFGH"), Point{7, 7}, Point{7, 14}) == 113);
}

// ── Bug 3: a tile with neighbours on both sides forms ONE cross-word ───────

TEST_CASE("Regression: C between A and T scores ACT once", "[regression][scoring]") {
  Board b(make_gaddag({}));
  b.place_word(letters("A"), Point{7, 7}, Point{7, 7});
  b.place_word(letters("T"), Point{9, 7}, Point{9, 7});
  // Main word CO: C(8,7)=3, O(8,8)=DLS→2 → 5. Cross-word ACT: 1+3+1 = 5. Total 10.
  CHECK(b.place_word(letters("CO"), Point{8, 7}, Point{8, 8}) == 10);
}

// ── Bug 4: blanks are remembered after they are placed ─────────────────────

TEST_CASE("Regression: board remembers blank tiles and scores them 0", "[regression][blank]") {
  Board b(make_gaddag({}));
  // AT with a blank T: (A1 + T0) × 2 (centre DWS) = 2.
  CHECK(b.place_word(letters("AT"), {false, true}, Point{7, 7}, Point{7, 8}) == 2);
  CHECK(b.blank_tiles[7][8]);
  CHECK_FALSE(b.blank_tiles[7][7]);
  // ATE: A1 + T(blank)0 + E1 = 2.
  CHECK(b.place_word(letters("ATE"), Point{7, 7}, Point{7, 9}) == 2);
}

TEST_CASE("Regression: env reward equals move score when blanks are on the board",
          "[regression][blank][env]") {
  auto g = make_gaddag({"AT", "TA", "ATE", "EAT", "TEA", "ETA", "ET", "TE"});
  ScrabbleEnv env(g, 1);
  env.set_rack(0, {Letter::A, Letter::BLANK});

  // Turn 1: play a move that uses the blank.
  auto moves = env.get_all_valid_moves_py();
  auto it = std::find_if(moves.begin(), moves.end(), [](const Move& m) {
    return std::find(m.is_blank.begin(), m.is_blank.end(), true) != m.is_blank.end();
  });
  REQUIRE(it != moves.end());
  const Move first = *it;
  auto r1 = env.step(static_cast<int>(it - moves.begin()));
  CHECK(r1.reward * 500.0f == static_cast<float>(first.score));

  // The blank is visible on the board and in the observation.
  const bool vert = is_vertical(first);
  int blank_r = -1, blank_c = -1;
  for (int k = 0; k < static_cast<int>(first.letters.size()); k++) {
    if (first.is_blank[k]) {
      blank_r = first.start.row + (vert ? k : 0);
      blank_c = first.start.col + (vert ? 0 : k);
    }
  }
  CHECK(env.board().blank_tiles[blank_r][blank_c]);
  std::vector<float> obs(OBS_DIM, -1.0f);
  env.fill_observation(obs.data());
  CHECK(obs[OBS_BLANK_OFFSET + blank_r * BOARD_COLS + blank_c] == 1.0f);
  int blank_count = 0;
  for (int i = 0; i < BOARD_ROWS * BOARD_COLS; i++)
    if (obs[OBS_BLANK_OFFSET + i] == 1.0f) blank_count++;
  CHECK(blank_count == 1);

  // Turn 2: every move that builds on the blank must give reward == move score.
  env.set_rack(1, {Letter::E});
  moves = env.get_all_valid_moves_py();
  REQUIRE(moves.size() > 1);
  for (int i = 0; i + 1 < static_cast<int>(moves.size()); i++) {
    if (!moves[i].is_placement()) continue;  // exchanges score 0 and are tested elsewhere
    ScrabbleEnv copy = env;
    CHECK(moves[i].score == reference_score(env.board(), moves[i]));
    auto r2 = copy.step(i);
    CHECK(r2.reward * 500.0f == static_cast<float>(moves[i].score));
  }
}

// ── Bug 5: move generation must find words that end on the anchor square ───

TEST_CASE("Regression: first move finds a word that ends on the centre square",
          "[regression][move_gen]") {
  Board b(make_gaddag({"AT", "TA"}));
  auto moves = b.get_all_valid_moves(letters("AT"));
  bool found = false;
  for (const auto& m : moves)
    if (word_of(m) == "AT" && m.start.row == 7 && m.start.col == 6 && !is_vertical(m)) found = true;
  CHECK(found);
}

TEST_CASE("Regression: HE on board, rack BEA finds BE (forming EH)", "[regression][move_gen]") {
  const std::vector<std::string> words = {"HE", "EH", "BE", "BA", "AB", "AE", "EA", "AH", "HA"};
  Board b(make_gaddag(words));
  b.place_word(letters("HE"), Point{7, 7}, Point{7, 8});
  auto moves = b.get_all_valid_moves(letters("BEA"));
  bool found = false;
  for (const auto& m : moves)
    if (word_of(m) == "BE" && m.start.row == 6 && m.start.col == 6 && !is_vertical(m)) found = true;
  CHECK(found);
  check_generator(b, words, letters("BEA"));
}

TEST_CASE("Regression: generator finds exactly the brute-force move set",
          "[regression][move_gen]") {
  const auto& words = small_dictionary();
  auto g = make_gaddag(words);
  const std::string pool = "AAEEEIOOSSTTRNHBC_";

  for (uint32_t seed = 1; seed <= 4; seed++) {
    std::mt19937 rng(seed);
    Board b(g);
    for (int turn = 0; turn < 10; turn++) {
      std::vector<Letter> rack;
      for (int i = 0; i < 7; i++) rack.push_back(char_to_letter(pool[rng() % pool.size()]));
      check_generator(b, words, rack);
      auto moves = b.get_all_valid_moves(rack);
      if (moves.empty()) continue;
      b.place_word(moves[rng() % moves.size()]);
      REQUIRE(b.validate_board().empty());
    }
  }
}

// ── Bug 6: the pass slot must not play a real move ─────────────────────────

TEST_CASE("Regression: pass slot passes when there are more than 4095 moves", "[regression][env]") {
  // All 3-letter words over A-Z: two blanks and an A give far more than 4,096 moves.
  std::vector<std::string> words;
  for (char a = 'A'; a <= 'Z'; a++)
    for (char b = 'A'; b <= 'Z'; b++)
      for (char c = 'A'; c <= 'Z'; c++) words.push_back(std::string{a, b, c});
  auto g = make_gaddag(words);

  ScrabbleEnv env(g, 3);
  env.set_rack(0, {Letter::BLANK, Letter::BLANK, Letter::A});
  REQUIRE(Board(g).get_all_valid_moves(env.rack(0)).size() >= MAX_MOVES_PER_ENV);

  constexpr int MAX = MAX_MOVES_PER_ENV;
  std::vector<int8_t> coords(MAX * 4);
  std::vector<uint8_t> lets(MAX * 7), blank(MAX * 7);
  std::vector<int16_t> scores(MAX);
  const int count =
      env.get_valid_moves(coords.data(), lets.data(), blank.data(), scores.data(), MAX);
  REQUIRE(count == MAX);
  const int pass = count - 1;
  CHECK(coords[pass * 4] == -1);

  // The python list agrees with the buffer: same size, pass last.
  auto py_moves = env.get_all_valid_moves_py();
  CHECK(static_cast<int>(py_moves.size()) == count);
  CHECK(py_moves.back().start.row == -1);

  // The 5 exchanges of {?, ?, A} are all kept: {?}, {??}, {A}, {?A}, {??A}.
  std::vector<int> placement_scores;
  int exchanges = 0;
  for (int i = 0; i < pass; i++) {
    if (coords[i * 4] == Move::EXCHANGE_ROW) {
      exchanges++;
    } else {
      CHECK(coords[i * 4] >= 0);
      placement_scores.push_back(scores[i]);
    }
  }
  CHECK(exchanges == 5);
  const int placements = static_cast<int>(placement_scores.size());
  CHECK(placements == pass - 5);

  // The kept placements are the highest-scoring ones.
  auto all = Board(g).get_all_valid_moves(env.rack(0));
  std::vector<int> all_scores;
  for (const auto& m : all) all_scores.push_back(m.score);
  std::sort(all_scores.rbegin(), all_scores.rend());
  for (int sc : placement_scores) CHECK(sc >= all_scores[placements - 1]);

  env.step(pass);
  CHECK(env.consecutive_passes() == 1);
  bool empty = true;
  for (int r = 0; r < BOARD_ROWS; r++)
    for (int c = 0; c < BOARD_COLS; c++)
      if (env.board().board[r][c] != Letter::BLANK) empty = false;
  CHECK(empty);
}

TEST_CASE("Regression: negative action index is rejected", "[regression][env]") {
  ScrabbleEnv env(make_gaddag({"AT", "TA"}), 0);
  CHECK_THROWS_AS(env.step(-1), std::out_of_range);
}

// ── First move must cover the centre square ────────────────────────────────

TEST_CASE("Regression: first move that stops just before the centre is rejected",
          "[regression][board]") {
  Board h(make_gaddag({}));
  CHECK_THROWS_AS(h.place_word(letters("CAT"), Point{7, 4}, Point{7, 6}), std::invalid_argument);
  Board v(make_gaddag({}));
  CHECK_THROWS_AS(v.place_word(letters("CAT"), Point{4, 7}, Point{6, 7}), std::invalid_argument);
}
