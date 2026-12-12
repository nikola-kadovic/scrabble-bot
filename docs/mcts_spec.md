# MCTS specification

Status: implemented in `cpp/include/scrabble/mcts.hpp`, `cpp/src/mcts.cpp` and
`scrabble_bot/mcts.py`.

## 1. Goal

Search the moves of a Scrabble position with AlphaZero-style PUCT, guided by a
policy/value network that the caller supplies. The search must:

1. **Not use hidden information.** The player to move does not know the
   opponent's rack or the order of the bag. The search must not know them either.
2. **Keep nodes small.** A node stores the move that leads to it (a delta), not a
   copy of the game state.
3. **Batch the network calls** over many games, so that one call evaluates one
   leaf from each game.

## 2. Hidden information: determinization (ISMCTS)

The root state is the real game state. Its hidden part, seen by the root player
`p`, is:

- the opponent's rack (its size is known, its tiles are not);
- the order of the bag (its contents are known only as "unseen tiles").

At the start of **each simulation**, the search:

1. copies the root state;
2. puts the opponent's rack back with the bag tiles into one pool of unseen tiles;
3. shuffles the pool, deals a new opponent rack of the same size, and keeps the
   rest, in the shuffled order, as the bag.

The simulation then plays down the tree in this sampled world. Future draws (for
both players) come from the shuffled bag, so they are also sampled.

The root player's own rack is never changed, so the moves at the root are the
same in every sample.

## 3. Nodes store deltas

### 3.1 The action key (`Action`, 16 bytes)

An action is the move from the parent to the node, identified by its content,
not by an index into a move list. (A move-list index means a different move in a
different sample, because the racks are different.)

| Field | Meaning |
|---|---|
| `row`, `col` | start square of the main word |
| `vertical` | direction |
| `length` | length of the main word |
| `num_new` | number of tiles played from the rack (1–7) |
| `tiles[7]` | the new tiles in board order, as the letter they show |
| `blank_mask` | bit `i` set: `tiles[i]` was played from a blank |
| `is_pass` | the pass move |
| `is_exchange` | an exchange: `tiles[0..num_new)` are the rack tiles given back (`BLANK` for a blank); the board fields are not used |

Two actions are equal when all fields are equal.

The full `Move` is rebuilt from the action and the board: walk `length` squares
from the start; an occupied square gives its board letter, an empty square takes
the next new tile. The board along a tree path is the same in every sample (the
same moves were played), so the rebuild is always correct.

### 3.2 The node

| Field | Meaning |
|---|---|
| `action` | the action from the parent |
| `prior` | P(s, a) from the network evaluation that added this node |
| `visits` | N(s, a) |
| `value_sum` | W(s, a), from the view of the player who **played** `action` |
| `available` | number of parent visits in which this action was legal |
| `first_child`, `next_sibling` | children as a linked list in the tree's node arena |
| `expanded` | the node has been evaluated by the network |

Nodes live in one `std::vector<Node>` for each tree. A node is about 48 bytes.

### 3.3 Fast legality check

Along a path, the board is the same in every sample; only the racks change. So a
child that is already in the tree is legal in this sample when the current rack
holds the tiles that its action needs (a blank for each bit in `blank_mask`).
An exchange is legal when the rack holds the tiles it gives back. The bag size is
public, so it is the same in every sample at a node: when an exchange was legal
there in one sample, the bag holds at least 7 tiles in all of them. The pass is
always legal. No move generation is needed for this check.

An exchange puts tiles back into the bag and shuffles it. `determinize()` seeds the
environment's own random generator from the sample's generator, so the draws after
an exchange are also a fresh sample, not a fixed hidden order.

## 4. One simulation

```
state = determinize(copy(root_state))
node  = root
loop:
    if state is done:                      → terminal leaf, go to BACKUP
    if node is not expanded:               → leaf, go to EVALUATE (expand)
    avail = children of node that are legal for state.rack
    for each child in avail: child.available += 1
    # Candidates: the first B moves of the sorted move list + the pass
    # (sorted by score + leave, see leave.hpp). Priors = softmax over candidates.
    if len(avail) < K:                     # K = max_children
        moves = generate moves for state   # full move generation
        if moves has a move that is not a child and len(avail) < min(K, len(moves)):
            → leaf, go to EVALUATE (widen)
    child = argmax over avail of PUCT(child)
    apply child.action to state
    node = child
```

**PUCT** (availability form, from ISMCTS):

```
Q(a) = W(a) / N(a)            (0 when N(a) = 0)
U(a) = c_puct · P(a) · sqrt(available(a)) / (1 + N(a))
select argmax Q(a) + U(a)
```

`available(a)` replaces `N(parent)` from AlphaZero. A move that is legal only in
some samples is then not explored more than it should be.

**EVALUATE.** Write the observation and the legal-move buffers of `state` into
the batch. After the network call:

- priors = softmax of the logits over the legal moves of `state` (pass included);
- **expand**: add the top-K moves by prior as children;
- **widen**: add new moves (not already children) by prior, until the node has
  K children that are legal in this sample;
- at the root, mix Dirichlet noise into the priors of the first expansion:
  `P = (1 − ε) · P + ε · Dir(α)`.

**BACKUP.** The leaf value `v` is from the view of the player to move at the
leaf. For each node on the path, add `+v` to `value_sum` when the player who
played the node's action is the leaf player, else `−v`. Add 1 to `visits`.

**Terminal value.** `tanh((score_to_move − score_other) / 200)`, from the view
of the player to move at the terminal state. The scores include the end-of-game
rack penalty (see `ScrabbleEnv`).

## 5. Batching (`VectorizedMCTS`)

`VectorizedMCTS` holds N trees, one for each game.

```
mcts.set_roots(vec_env)                     # copy each game's state as a root
for _ in range(num_simulations):
    k = mcts.select_leaves()                # one leaf per tree that needs the network
    if k > 0:
        logits, values = inference_fn(mcts.leaf_observations[:k], mcts.leaf_move_coords[:k],
                                      mcts.leaf_move_letters[:k], mcts.leaf_move_scores[:k],
                                      mcts.leaf_num_moves[:k])
        mcts.expand_and_backup(logits, values)
visits = mcts.root_visits                   # [N, MAX_MOVES_PER_ENV] float32
```

- `select_leaves()` runs one simulation in each tree. A tree whose simulation
  ends in a terminal state backs up at once and gives no leaf.
- The leaf buffers have the same layout as the `VectorizedEnv` buffers, so the
  same inference function works for both.
- `select_leaves()` runs the trees in parallel with OpenMP, and releases the GIL.
- `root_visits[i, j]` is the visit count of root move `j`, where `j` is the
  index in the game's own move list (`vec_env.move_*[i]`). Moves that are not
  root children have 0.

The first `select_leaves()` after `set_roots()` evaluates the roots.

## 6. Configuration (`MCTSConfig`)

| Field | Default |
|---|---|
| `c_puct` | 1.5 |
| `max_children` (K) | 64 |
| `explore_bound` (B) | 64 (0 = no bound) |
| `dirichlet_alpha` | 0.03 |
| `dirichlet_epsilon` | 0.25 (0 turns noise off) |
| `value_scale` | 200 |

## 7. Python layer (`scrabble_bot/mcts.py`)

- `run_search(mcts, vec_env, inference_fn, num_simulations)` → root visits.
- `select_actions(visits, num_moves, temperature)` → actions: proportional to
  `visits^(1/temperature)`, or argmax when the temperature is 0.
- `MCTSAgent.self_play(num_steps)` plays `VectorizedEnv` games with the search,
  and pushes `(obs, visit distribution, z, n_moves)` into a `ReplayBuffer` when
  each game ends. Temperature 1 for the first 15 plies of a game, then 0.

## 8. Limits and known issues

- **Shallow search.** At opponent nodes the sampled rack changes in every
  simulation, so widening often stops a simulation there. This is expected: it
  spends the budget on many different opponent replies, not on deep lines.
- **Priors from different samples.** Children added by widening get priors from
  a different network evaluation than the older children. The priors are not
  normalized again.
- **Unvisited children** have Q = 0.
- **Move cut.** Only the 4,095 highest-scoring moves of a position can be
  searched (the environment cut).
