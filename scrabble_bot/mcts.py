"""
Determinized PUCT search (ISMCTS) driven from Python. See docs/mcts_spec.md.

The tree search runs in C++ (VectorizedMCTS). This module:
  - run_search: runs the simulations and calls the inference function once per
    simulation step, with one leaf from each game in the batch.
  - select_actions: picks moves from root visit counts with a temperature.
  - MCTSAgent: self-play with the search; writes AlphaZero training transitions
    into a ReplayBuffer.

The inference function has the same signature as for ScrabbleVecEnv:
    inference_fn(obs, coords, letters, scores, n) -> (policy_logits [K, MAX_MOVES], values [K])
"""

from __future__ import annotations

from typing import Callable, Optional

import numpy as np

from scrabble_bot._cpp_ext import (
    MAX_MOVES_PER_ENV,
    MCTSConfig,
    VectorizedEnv,
    VectorizedMCTS,
)
from scrabble_bot.replay_buffer import ReplayBuffer

InferenceFn = Callable[..., tuple[np.ndarray, np.ndarray]]

# Observation metadata (see ScrabbleEnv::fill_observation).
_META = 6102
_SCORE_NORM = 500.0


def run_search(
    mcts: VectorizedMCTS,
    vec_env: VectorizedEnv,
    inference_fn: InferenceFn,
    num_simulations: int,
) -> np.ndarray:
    """Search from the current state of every game in vec_env.

    Returns:
        visits: [N, MAX_MOVES_PER_ENV] float32. visits[i, j] is the visit count of
        move j in game i's move list (vec_env.move_* buffers). The first
        simulation evaluates the root, so each row sums to num_simulations - 1.
    """
    mcts.set_roots(vec_env)
    for _ in range(num_simulations):
        k = mcts.select_leaves()
        if k == 0:
            continue
        logits, values = inference_fn(
            mcts.leaf_observations[:k],
            mcts.leaf_move_coords[:k],
            mcts.leaf_move_letters[:k],
            mcts.leaf_move_scores[:k],
            mcts.leaf_num_moves[:k],
        )
        mcts.expand_and_backup(
            np.ascontiguousarray(logits, dtype=np.float32),
            np.ascontiguousarray(values, dtype=np.float32),
        )
    return mcts.root_visits.copy()


def select_actions(
    visits: np.ndarray,
    num_moves: np.ndarray,
    temperature: np.ndarray | float,
    rng: Optional[np.random.Generator] = None,
) -> np.ndarray:
    """Pick one action per game from root visit counts.

    temperature > 0: sample with probability proportional to visits^(1/temperature).
    temperature == 0: the most visited move (the first one on a tie).
    A game with no visits (for example num_simulations <= 1) picks uniformly.
    """
    rng = rng if rng is not None else np.random.default_rng()
    n_games = visits.shape[0]
    temps = np.broadcast_to(np.asarray(temperature, dtype=np.float64), (n_games,))
    actions = np.empty(n_games, dtype=np.int32)
    for i in range(n_games):
        n = int(num_moves[i])
        v = visits[i, :n].astype(np.float64)
        if v.sum() <= 0:
            actions[i] = rng.integers(n)
        elif temps[i] == 0:
            actions[i] = int(np.argmax(v))
        else:
            p = v ** (1.0 / temps[i])
            actions[i] = rng.choice(n, p=p / p.sum())
    return actions


class MCTSAgent:
    """Self-play with the search, for AlphaZero-style training data.

    Each step searches every game, plays one move in every game, and stores
    (obs, visit distribution, n_moves) for the player to move. When a game ends,
    every stored position of that game gets its value target
    z = tanh((own final score - opponent final score) / value_scale)
    and is pushed into the replay buffer.
    """

    def __init__(
        self,
        gaddag,
        num_envs: int,
        inference_fn: InferenceFn,
        replay_buffer: ReplayBuffer,
        num_simulations: int = 50,
        config: Optional[MCTSConfig] = None,
        temperature_plies: int = 15,
        seed: int = 0,
    ):
        self.config = config if config is not None else MCTSConfig()
        self.vec_env = VectorizedEnv(gaddag, num_envs, seed)
        self.vec_env.reset_all()
        self.mcts = VectorizedMCTS(num_envs, self.config, seed + 1)
        self.inference_fn = inference_fn
        self.replay_buffer = replay_buffer
        self.num_simulations = num_simulations
        self.temperature_plies = temperature_plies
        self.rng = np.random.default_rng(seed)

        self._ply = np.zeros(num_envs, dtype=np.int32)
        self._history: list[list[tuple[np.ndarray, np.ndarray, int, int]]] = [
            [] for _ in range(num_envs)
        ]

    @property
    def num_envs(self) -> int:
        return self.vec_env.num_envs

    def step(self) -> int:
        """Search and play one move in every game. Returns the number of games that ended."""
        env = self.vec_env
        visits = run_search(self.mcts, env, self.inference_fn, self.num_simulations)

        obs = env.observations.copy()
        n_moves = env.num_moves.copy()
        temps = np.where(self._ply < self.temperature_plies, 1.0, 0.0)
        actions = select_actions(visits, n_moves, temps, self.rng)

        for i in range(self.num_envs):
            total = visits[i].sum()
            policy = visits[i] / total if total > 0 else np.zeros(MAX_MOVES_PER_ENV, np.float32)
            player = int(round(obs[i, _META + 2]))
            self._history[i].append((obs[i], policy.astype(np.float32), int(n_moves[i]), player))

        np.copyto(env.actions, actions)
        env.step_all()

        finished = 0
        for i in np.flatnonzero(env.dones):
            # The env has already reset; rebuild the final scores from the last
            # observation and the reward of the last move.
            scores = obs[i, _META:_META + 2] * _SCORE_NORM
            mover = int(round(obs[i, _META + 2]))
            scores[mover] += env.rewards[i] * _SCORE_NORM
            scores = np.round(scores)
            for o, policy, n, player in self._history[i]:
                z = float(np.tanh((scores[player] - scores[1 - player]) / self.config.value_scale))
                self.replay_buffer.push(o, policy, z, n)
            self._history[i] = []
            self._ply[i] = 0
            finished += 1
        self._ply[env.dones == 0] += 1
        return finished

    def self_play(self, num_steps: int) -> int:
        """Run num_steps steps. Returns the number of games that ended."""
        return sum(self.step() for _ in range(num_steps))
