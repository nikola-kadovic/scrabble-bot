"""Tile exchange, the public-information observation block, the move sort order and
the search's exploration bound, through the bindings."""

import numpy as np

from scrabble_bot._cpp_ext import (
    MIN_BAG_FOR_EXCHANGE,
    OBS_DIM,
    OBS_PUBLIC_DIM,
    OBS_PUBLIC_OFFSET,
    Gaddag,
    LastAction,
    Letter,
    MCTSConfig,
    Move,
    ScrabbleEnv,
    VectorizedEnv,
    VectorizedMCTS,
    leave_value,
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


# ── Sort order and exploration bound ─────────────────────────────────────────


def test_move_list_is_sorted_by_static_value():
    env = ScrabbleEnv(gaddag(["AT", "TA", "ATE", "EAT", "TEA", "BE", "BED", "BAD"]), 0)
    env.set_rack(0, [Letter.A, Letter.T, Letter.E, Letter.B, Letter.D, Letter.Q, Letter.S])
    moves = env.get_valid_moves()
    values = env.static_values()
    assert len(values) == len(moves) - 1  # no value for the pass
    assert all(a >= b for a, b in zip(values, values[1:]))
    assert leave_value([Letter.BLANK], 50) > leave_value([Letter.Q], 50)


def test_explore_bound_limits_root_visits():
    from scrabble_bot.mcts import run_search
    from scrabble_bot.vec_env import TestingValuationFunction

    venv = VectorizedEnv(gaddag(["AT", "TA", "ATE", "EAT", "TEA", "ETA", "ET", "TE"]), 2, 0)
    venv.reset_all()
    mcts = VectorizedMCTS(2, MCTSConfig(explore_bound=3), 1)
    visits = run_search(mcts, venv, TestingValuationFunction(), num_simulations=40)
    n = venv.num_moves
    for i in range(2):
        searched = np.nonzero(visits[i, : n[i]])[0]
        # Only the first 3 moves of the sorted list and the pass get visits.
        assert set(searched.tolist()) <= {0, 1, 2, int(n[i]) - 1}
