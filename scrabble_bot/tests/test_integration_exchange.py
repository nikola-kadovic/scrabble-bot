"""Tile exchange and the public-information observation block, through the bindings."""

import numpy as np

from scrabble_bot._cpp_ext import (
    MIN_BAG_FOR_EXCHANGE,
    OBS_DIM,
    OBS_PUBLIC_DIM,
    OBS_PUBLIC_OFFSET,
    Gaddag,
    LastAction,
    Letter,
    Move,
    ScrabbleEnv,
    VectorizedEnv,
)


def gaddag(words):
    g = Gaddag()
    g.build_from_words(words)
    return g


def test_exchange_moves_are_listed_before_the_pass():
    env = ScrabbleEnv(gaddag(["ZZZ"]), 0)
    moves = env.get_valid_moves()
    assert moves[-1].is_pass
    exchanges = [m for m in moves if m.is_exchange]
    assert len(exchanges) == len(moves) - 1  # no word can be played
    assert all(m.score == 0 and m.start.row == -2 for m in exchanges)
    assert MIN_BAG_FOR_EXCHANGE == 7


def test_step_exchange_keeps_rack_size_and_records_last_action():
    env = ScrabbleEnv(gaddag(["ZZZ"]), 1)
    rack = env.rack
    result = env.step_exchange(rack[:2])
    assert result.reward == 0.0
    assert not result.done
    assert env.current_player == 1
    assert env.consecutive_passes == 1
    assert env.last_action(0) == LastAction.EXCHANGE
    assert env.last_action_tiles(0) == 2
    env.play(Move.pass_move())
    assert env.last_action(1) == LastAction.PASS
    assert env.current_player == 0
    assert len(env.rack) == 7


def test_public_block_from_the_movers_view():
    env = ScrabbleEnv(gaddag(["ZZZ"]), 2)
    obs = env.observation()
    assert obs.shape == (OBS_DIM,)
    pub = obs[OBS_PUBLIC_OFFSET:OBS_PUBLIC_OFFSET + OBS_PUBLIC_DIM]
    unseen = np.array(env.unseen_counts(0))
    assert unseen.sum() == env.bag_remaining + 7  # bag + opponent rack
    np.testing.assert_allclose(pub[:27], unseen / 12.0)
    assert pub[27] == np.float32(env.bag_remaining / 86.0)
    assert pub[28] == 1.0  # opponent holds 7 tiles
    assert pub[29] == 1.0  # exchange allowed
    assert pub[32] == 1.0  # opponent's last action: none


def test_vectorized_env_obs_has_public_block():
    env = VectorizedEnv(gaddag(["AT", "TA"]), 3, 0)
    env.reset_all()
    pub = env.observations[:, OBS_PUBLIC_OFFSET:]
    assert pub.shape == (3, OBS_PUBLIC_DIM)
    assert np.all(pub[:, 29] == 1.0)
    # Unseen counts sum to bag + opponent rack = 100 - 7 = 93 tiles.
    np.testing.assert_allclose(pub[:, :27].sum(axis=1) * 12.0, 93.0, rtol=1e-5)


def test_exchange_letters_round_trip_with_blank():
    m = Move.exchange([Letter.A, Letter.BLANK])
    assert m.is_exchange and not m.is_pass and not m.is_placement
    assert m.letters == [Letter.A, Letter.BLANK]
    assert m.is_blank == [False, True]
