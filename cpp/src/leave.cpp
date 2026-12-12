#include "scrabble/leave.hpp"

namespace scrabble {

namespace {

// Single-tile leave values in points, A..Z then blank. Rough values: a blank and
// an S help to make bingos; Q, V and W are hard to play.
constexpr std::array<float, 27> TILE_LEAVE = {
    1.0f,  -2.0f, 0.9f,  0.5f, 3.5f, -2.2f, -1.8f, 1.1f,  -0.5f, -1.5f, -0.5f, -0.2f, 0.6f, 0.5f,
    -1.5f, -0.5f, -7.0f, 1.1f, 8.0f, 0.0f,  -3.0f, -5.5f, -3.8f, 3.3f,  -0.6f, 5.1f,  25.0f};

constexpr float DUPLICATE_PENALTY = 3.0f;  // for each extra copy of a letter
constexpr float BALANCE_PENALTY = 2.0f;    // for each vowel too many or too few
constexpr float Q_WITH_U_BONUS = 4.0f;     // a U makes a kept Q less bad

bool is_vowel(int i) { return i == 0 || i == 4 || i == 8 || i == 14 || i == 20; }  // AEIOU

int face_value(const TileCounts& t) {
  int v = 0;
  for (int i = 0; i < 26; i++) v += t[i] * LETTER_SCORES[i];  // a blank is worth 0
  return v;
}

}  // namespace

TileCounts count_tiles(const std::vector<Letter>& tiles) {
  TileCounts c{};
  for (Letter l : tiles) c[static_cast<uint8_t>(l)]++;
  return c;
}

float leave_value(const TileCounts& leave, int bag_size, const TileCounts& unseen) {
  if (bag_size == 0) {
    const int kept = face_value(leave);
    int n = 0;
    for (int c : leave) n += c;
    return n == 0 ? 2.0f * static_cast<float>(face_value(unseen))
                  : -2.0f * static_cast<float>(kept);
  }
  float v = 0.0f;
  int n = 0, vowels = 0;
  for (int i = 0; i < 27; i++) {
    const int c = leave[i];
    if (c == 0) continue;
    n += c;
    v += TILE_LEAVE[i] * static_cast<float>(c);
    if (i < 26 && c > 1) v -= DUPLICATE_PENALTY * static_cast<float>(c - 1);
    if (is_vowel(i)) vowels += c;
  }
  if (leave[16] > 0 && leave[20] > 0) v += Q_WITH_U_BONUS;  // Q and U
  if (n > 0) {
    // About 40% vowels is a good balance; blanks count as either.
    const float consonants = static_cast<float>(n - vowels - leave[26]);
    const float diff =
        static_cast<float>(vowels) - 0.4f * (static_cast<float>(vowels) + consonants);
    const float off = diff < 0.0f ? -diff : diff;
    if (off > 1.0f) v -= BALANCE_PENALTY * (off - 1.0f);
  }
  return v;
}

}  // namespace scrabble
