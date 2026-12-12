#pragma once

// Static move value = score + leave value. It is only a sort order for the move
// list: the tree search explores the first MCTSConfig::explore_bound moves of it.
// It removes no move, and the network still scores every move.

#include <array>
#include <vector>

#include "scrabble/letter.hpp"

namespace scrabble {

// Tile counts per Letter (index 26 = blank).
using TileCounts = std::array<int, 27>;

TileCounts count_tiles(const std::vector<Letter>& tiles);

// Approximate value, in points, of the tiles kept on the rack after a move.
//  - bag_size > 0: a sum of single-tile values, a penalty for duplicate letters,
//    and a penalty when the vowel/consonant balance is poor.
//  - bag_size == 0 (endgame): kept tiles cost twice their face value (if the
//    opponent goes out, they lose them and the opponent gains them). Going out
//    (no tile kept) gains twice the face value of `unseen` (the opponent's rack).
// A rough hand-made table: good enough as a sort order, not as a strategy.
float leave_value(const TileCounts& leave, int bag_size, const TileCounts& unseen);

}  // namespace scrabble
