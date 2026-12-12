"""Regression tests through the Python bindings for the scoring, blank-tile,
move-generation and pass-action bugs."""

import os

import numpy as np
import pytest

from scrabble_bot._cpp_ext import (
    MAX_MOVES_PER_ENV,
    OBS_BLANK_OFFSET,
    OBS_DIM,
    OBS_PUBLIC_DIM,
    OBS_PUBLIC_OFFSET,
    Board,
    Gaddag,
    Letter,
    ScrabbleEnv,
    VectorizedEnv,
    char_to_letter,
    letter_to_char,
)

WORDLIST = os.path.join("dictionary", "nwl_2023.txt")


def gaddag(words):
    g = Gaddag()
    g.build_from_words(words)
    return g


def L(s):
    return [char_to_letter(c) for c in s]


def word_of(move):
    return "".join(letter_to_char(x) for x in move.letters)


# ── Scoring ──────────────────────────────────────────────────────────────────


def test_existing_tiles_count_in_main_word():
    b = Board(gaddag([]))
    b.place_word(L("ACE"), (7, 5), (7, 7))
    assert b.place_word(L("ACES"), (7, 5), (7, 8)) == 6


def test_bingo_needs_seven_tiles_played():
    b = Board(gaddag([]))
    b.place_word(L("A"), (7, 7), (7, 7))
    # 7-letter word, only 6 tiles played: no bonus.
    assert b.calculate_score(L("BCDAEFG"), (7, 4), False) == 16
    # 8-letter word, 7 tiles played: bonus.
    assert b.calculate_score(L("ABCDEFGH"), (7, 7), False) == 113


def test_tile_between_two_neighbours_forms_one_cross_word():
    b = Board(gaddag([]))
    b.place_word(L("A"), (7, 7), (7, 7))
    b.place_word(L("T"), (9, 7), (9, 7))
    # CO = 3 + O on DLS (2) = 5; cross-word ACT = 5.
    assert b.place_word(L("CO"), (8, 7), (8, 8)) == 10


def test_board_remembers_blanks():
    b = Board(gaddag([]))
    assert b.place_word(L("AT"), (7, 7), (7, 8), [False, True]) == 2
    assert b.blank_tiles == {(7, 8)}
    assert b.calculate_score(L("ATE"), (7, 7), False) == 2
    assert b.calculate_score(L("ATE"), (7, 7), False, [False, False, True]) == 1


# ── Move generation ──────────────────────────────────────────────────────────


def test_first_move_can_end_on_centre():
    b = Board(gaddag(["AT", "TA"]))
    moves = b.get_all_valid_moves(L("AT"))
    assert any(
        word_of(m) == "AT" and (m.start.row, m.start.col, m.end.row, m.end.col) == (7, 6, 7, 7)
        for m in moves
    )


def test_word_ending_on_hook_square_is_found():
    b = Board(gaddag(["HE", "EH", "BE"]))
    b.place_word(L("HE"), (7, 7), (7, 8))
    moves = b.get_all_valid_moves(L("BEA"))
    be = [m for m in moves if word_of(m) == "BE" and (m.start.row, m.start.col) == (6, 6)]
    assert len(be) == 1
    # BE: B on DLS (6) + E (1) = 7; cross-word EH: 1 + 4 = 5.
    assert be[0].score == 12


# ── Environment ──────────────────────────────────────────────────────────────


def test_observation_has_blank_plane():
    env = VectorizedEnv(gaddag(["AT", "TA"]), 2, 0)
    env.reset_all()
    assert env.observations.shape == (2, OBS_DIM)
    assert OBS_PUBLIC_OFFSET == OBS_BLANK_OFFSET + 225
    assert OBS_DIM == OBS_PUBLIC_OFFSET + OBS_PUBLIC_DIM
    assert np.all(env.observations[:, OBS_BLANK_OFFSET:OBS_PUBLIC_OFFSET] == 0.0)


def test_negative_action_is_rejected():
    env = ScrabbleEnv(gaddag(["AT", "TA"]), 0)
    with pytest.raises(IndexError):
        env.step(-1)
    vec = VectorizedEnv(gaddag(["AT", "TA"]), 1, 0)
    vec.reset_all()
    vec.actions[0] = -1
    with pytest.raises(IndexError):
        vec.step_all()


@pytest.mark.skipif(not os.path.exists(WORDLIST), reason="NWL 2023 word list not downloaded")
def test_pass_slot_passes_when_moves_exceed_buffer():
    g = Gaddag()
    g.build_from_file(WORDLIST, use_cache=True)
    env = ScrabbleEnv(g, 0)
    rack = [Letter.BLANK, Letter.BLANK] + L("ESRAT")
    assert len(Board(g).get_all_valid_moves(rack)) >= MAX_MOVES_PER_ENV
    env.set_rack(0, rack)

    moves = env.get_valid_moves()
    assert len(moves) == MAX_MOVES_PER_ENV
    assert moves[-1].start.row == -1  # pass sentinel is last

    env.step(len(moves) - 1)
    assert env.consecutive_passes == 1  # a pass, not a real move
    assert env.player_scores == (0, 0)
