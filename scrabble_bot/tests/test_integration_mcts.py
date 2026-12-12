"""Integration tests for the determinized MCTS (C++ VectorizedMCTS + scrabble_bot.mcts)."""

import numpy as np
import pytest

from scrabble_bot._cpp_ext import (
    MAX_MOVES_PER_ENV,
    Gaddag,
    MCTSConfig,
    VectorizedEnv,
    VectorizedMCTS,
)
from scrabble_bot.mcts import MCTSAgent, run_search, select_actions
from scrabble_bot.replay_buffer import ReplayBuffer
from scrabble_bot.vec_env import TestingValuationFunction

TWO_LETTER = (
    "AA AB AD AE AG AH AI AL AM AN AR AS AT AW AX AY BA BE BI BO BY DA DE DO ED EF EH EL "
    "EM EN ER ES ET EX FA FE GI GO HA HE HI HO ID IF IN IS IT JO KA KI LA LI LO MA ME MI "
    "MO MU MY NA NE NO NU OD OE OF OH OM ON OP OR OS OW OX OY PA PE PI QI RE SH SI SO TA "
    "TE TI TO UH UM UN UP UR US UT WE WO XI XU YA YE YO ZA"
).split()


def gaddag(words):
    g = Gaddag()
    g.build_from_words(words)
    return g


def test_run_search_visits():
    N, sims = 4, 20
    vec = VectorizedEnv(gaddag(TWO_LETTER), N, 3)
    vec.reset_all()
    mcts = VectorizedMCTS(N, MCTSConfig(max_children=16), 5)
    visits = run_search(mcts, vec, TestingValuationFunction(), sims)

    assert visits.shape == (N, MAX_MOVES_PER_ENV)
    np.testing.assert_array_equal(visits.sum(axis=1), np.full(N, sims - 1))
    for i in range(N):
        assert np.all(visits[i, vec.num_moves[i]:] == 0)
        assert np.count_nonzero(visits[i]) <= 16


def test_expand_and_backup_checks_shapes():
    vec = VectorizedEnv(gaddag(TWO_LETTER), 2, 0)
    vec.reset_all()
    mcts = VectorizedMCTS(2)
    mcts.set_roots(vec)
    k = mcts.select_leaves()
    assert k == 2
    with pytest.raises(ValueError):
        mcts.expand_and_backup(np.zeros((k, 10), np.float32), np.zeros(k, np.float32))
    mcts.expand_and_backup(np.zeros((k, MAX_MOVES_PER_ENV), np.float32), np.zeros(k, np.float32))


def test_select_actions():
    visits = np.zeros((3, MAX_MOVES_PER_ENV), np.float32)
    visits[0, :3] = [1, 5, 2]
    visits[1, :2] = [0, 9]
    n = np.array([3, 2, 4], np.int32)  # game 2 has no visits
    rng = np.random.default_rng(0)
    greedy = select_actions(visits, n, 0.0, rng)
    assert greedy[0] == 1 and greedy[1] == 1
    assert 0 <= greedy[2] < 4
    sampled = select_actions(visits, n, 1.0, rng)
    assert all(0 <= sampled[i] < n[i] for i in range(3))
    assert sampled[1] == 1  # only move 1 has visits


def test_self_play_pushes_finished_games():
    # No word can be played (it needs more Q/Z tiles than the bag has), so every
    # game is six scoreless turns (exchanges and passes) and then ends.
    agent_buffer = ReplayBuffer(capacity=100)
    N = 3
    agent = MCTSAgent(
        gaddag(["QQQZZZ"]),
        num_envs=N,
        inference_fn=TestingValuationFunction(),
        replay_buffer=agent_buffer,
        num_simulations=4,
        seed=1,
    )
    assert agent.self_play(5) == 0
    assert len(agent_buffer) == 0
    assert agent.self_play(1) == N
    assert len(agent_buffer) == 6 * N

    policy = agent_buffer.mcts_policy[: 6 * N]
    np.testing.assert_allclose(policy.sum(axis=1), 1.0)
    # The bag is full, so every position offers exchanges plus the pass, and the
    # policy has no mass past the legal moves.
    n_moves = agent_buffer.n_moves[: 6 * N]
    assert np.all(n_moves > 1)
    for row, n in zip(policy, n_moves):
        assert np.all(row[n:] == 0.0)

    # After six scoreless turns each player loses their own rack value; z uses those
    # final scores. Positions alternate player 0, player 1, ...
    final = agent.vec_env.final_scores
    assert np.all(final <= 0) and np.any(final < 0)
    z = agent_buffer.value_target[: 6 * N].reshape(N, 6)
    for i in range(N):
        z0 = np.tanh((final[i, 0] - final[i, 1]) / 200.0)
        np.testing.assert_allclose(z[i], [z0, -z0] * 3, rtol=1e-6)


def test_self_play_real_moves():
    buffer = ReplayBuffer(capacity=10_000)
    agent = MCTSAgent(
        gaddag(TWO_LETTER),
        num_envs=2,
        inference_fn=TestingValuationFunction(),
        replay_buffer=buffer,
        num_simulations=8,
        seed=2,
    )
    agent.self_play(10)
    # Moves were played: the boards are no longer empty.
    board = agent.vec_env.observations[:, :6075].reshape(2, 15, 15, 27)
    assert np.any(board[..., 26] == 0.0)
