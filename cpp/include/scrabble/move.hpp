#pragma once

#include <vector>

#include "letter.hpp"
#include "point.hpp"

namespace scrabble {

// Three kinds of move:
//  - placement: start/end are the word span; letters are the letters at each position
//    (A-Z, never BLANK); is_blank marks positions played from a blank tile.
//  - exchange:  start = end = (-2,-2); letters are the rack tiles given back
//    (BLANK for a blank tile, with is_blank true); score 0.
//  - pass:      start = end = (-1,-1); no letters; score 0.
struct Move {
  static constexpr int PASS_ROW = -1;
  static constexpr int EXCHANGE_ROW = -2;

  Point start;
  Point end;
  std::vector<Letter> letters;
  std::vector<bool> is_blank;
  int score;
  // Placement direction: start.row == end.row → horizontal; start.col == end.col → vertical

  Move(Point s, Point e, std::vector<Letter> l, std::vector<bool> blank_mask, int sc)
      : start(s), end(e), letters(std::move(l)), is_blank(std::move(blank_mask)), score(sc) {}

  bool is_pass() const noexcept { return start.row == PASS_ROW; }
  bool is_exchange() const noexcept { return start.row == EXCHANGE_ROW; }
  bool is_placement() const noexcept { return start.row >= 0; }

  static Move pass() {
    return Move{Point{PASS_ROW, PASS_ROW}, Point{PASS_ROW, PASS_ROW}, {}, {}, 0};
  }
  static Move exchange(std::vector<Letter> tiles) {
    std::vector<bool> blank;
    blank.reserve(tiles.size());
    for (Letter t : tiles) blank.push_back(t == Letter::BLANK);
    return Move{Point{EXCHANGE_ROW, EXCHANGE_ROW}, Point{EXCHANGE_ROW, EXCHANGE_ROW},
                std::move(tiles), std::move(blank), 0};
  }
};

}  // namespace scrabble
