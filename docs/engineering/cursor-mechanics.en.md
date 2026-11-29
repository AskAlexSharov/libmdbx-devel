# libmdbx cursor mechanics — states, laws, transition tables

> English translation of the canonical document
> [cursor-mechanics.md](cursor-mechanics.md) (Russian); both are updated in
> the same PR — the Russian text is authoritative. Statement format:
> «law → derivation» or «measured by CM-…». Code anchors are given as
> `file:function` at the commit pinned in [Method](#method).
> Related: positioning rules R1–R5 and invariants PAIR-N6/N7, INV-CC4/CC5 —
> [libmdbx-invariants.md](libmdbx-invariants.md) §5, §7 (cited here, not
> duplicated); the state-byte zone contract — the header of
> [src/cursor.h](../../src/cursor.h).

## 1. Method

- **Probe set** (all observable state is expressed through it): `eof`,
  `on_first`, `on_last`, `on_first_dup`, `on_last_dup`, `GET_CURRENT`,
  `NEXT`, `PREV` — each runs on a `mdbx_cursor_copy()` copy so the probes
  never move the cursor under observation.
- **Provenance of statements**: «by L-N» — derived from a law of section 3;
  «measured» — confirmed by `tests/ut/cursor/mechanics-measure.c++`
  (the `CM|` lines), 22 179 scenarios: 21 756 (the get-op matrix) + 249
  (put/del) + 15 (multi-cursor).
- **Pin**: the statements hold for `src/` at the commit recorded in the PR
  of this document; anchors are at function level.

## 2. State carriers

The cursor state is exactly the following fields (everything else is
invisible to the user):

| Carrier | Where | Content |
|---|---|---|
| `combo_state` | `src/internals.h` (`struct MDBX_cursor`) | one 32-bit word = the `z_*` flag byte + `top` (stack top, −1 = not positioned) + `stash` (levels parked above `top`). A negative word = not positioned; one store resets the cursor (`z_poor_mark`, `z_fresh_mark`) |
| `pg[]`, `ki[]` | there | the position stack: page + index per tree level; depth `CURSOR_STACK_SIZE = 16 + MDBX_WORDBITS/4` (24 on 64-bit); live range `0..top+stash` |
| the inner cursor | `cursor_couple_t.inner` | a full `MDBX_cursor` with its own `combo_state`/stack + `nested_tree` — the DUPSORT value axis |
| `subcur` | there | the outer cursor's pointer to the inner one; non-NULL ⇔ DUPSORT table |
| `signature` | there | lifecycle: `live` / `ready4dispose` (unbound, reusable) / `wait4eot` (closed inside a nested transaction) |
| `backup` | there | the shadow snapshot taken on entering a nested transaction |
| `txn`, `tree`, `dbi_state`, `clc` | there | binding: transaction, live tree header, DBI state, comparators |
| `next` | there | the link in `txn->cursors[dbi]` — how mutations and structural events find the cursors |

The flag byte (`src/cursor.h`, `enum cursor_state`; the zone contract is
pinned by `STATIC_ASSERT`):

| Bit | Flag | Meaning |
|---|---|---|
| 0x01 | `z_inner` | this is the inner cursor of a couple |
| 0x02 | `z_gcu_preparation` | GC-update preparation |
| 0x04 | `z_fresh` | fresh: a relative move degenerates to FIRST/LAST |
| 0x08 | `z_after_delete` | the previous operation was a delete; physically standing on the next record; the nearest relative move is swallowed |
| 0x10 | `z_inner_tail_deleted` | the inner cursor is past the tail of the key's values; a repeated delete is a legal no-op |
| 0x20 | `z_eof_soft` | logical end, physically on the last record; the current position is readable |
| 0x40 | `z_eof_hard` | logically past the end; CRUD forbidden; a backward move re-enters the last record |
| 0x80 | `z_hollow` | position undefined (the stack may be warm) |

Byte zones: `0x00–0x07` plain, `0x08–0x3F` edge, `0x40–0x7F` eof,
`0x80…`/`top<0` hollow — see L-1.

Predicates (all pure functions of the byte and `top`): `is_poor` (`top<0`),
`is_pointed`, `is_hollow` (`flags<0`), `is_eof` (`flags>=z_eof_soft`),
`is_filled` (`flags<z_eof_hard`), `inner_pointed/filled/hollow`,
`inner_tail_deleted`, `be_poor`, `be_filled`, `eof_hard_clear`,
`inner_gone` — `src/cursor.h`.

## 3. Laws

**L-1 — Zones.** The state byte is monotone: plain (full access) → edge
(the position is readable, CRUD possible: `z_after_delete`,
`z_inner_tail_deleted`) → eof (CRUD forbidden, the position partially
readable) → hollow (nothing to read). The admissibility and the outcome of
every operation follow from the zone, not from separate checks.

**L-2 — EOF is logical, the position is physical.** eof-states do not erase
the position: `z_eof_soft` — physically on the last record; `z_eof_hard` —
physically past it (`ki==numkeys`) or on it. A backward move from hard
re-enters the last record; a forward move from eof returns `MDBX_NOTFOUND`
without moving; after every forward move `z_eof_hard` is cleared when `ki`
is inside the page (`eof_hard_clear`).

**L-3 — A relative move is one step.** `NEXT*`/`PREV*` move exactly one
position along their axis. `z_after_delete` swallows the nearest relative
move (the physical position is already the next record). `z_fresh`
degenerates to FIRST (forward) / LAST (backward). The failure
discriminator of a relative move: poor with `z_after_delete` → `NOTFOUND`;
poor/hollow without it → `MDBX_ENODATA`.

**L-4 — The outer+inner couple.** In a DUPSORT couple a relative move first
runs the inner cursor (the values of the current key); its exhaustion means
moving to the adjacent key for `NEXT`/`PREV` and the dupset boundary
(`MDBX_NOTFOUND`) for `*_DUP`. The `V*` value-axis states are a projection
of the inner cursor (`nested_tree`: a sub-page or a sub-tree,
`cursor_dupsort_setup`).

**L-5 — Mutations mark, never move.** An insert shifts `ki` by +1 only for
cursors strictly to the right of the insertion point (a replace-insert does
not shift). A delete: the cursor standing on the deleted node gets
`z_after_delete` and an inner reset; one standing to the right gets
`ki−=1`. There are no other moves of foreign positions.

**L-6 — Past-the-tail canonicalization.** `ki==numkeys` is legal only in
the single eof state `z_eof_soft|z_eof_hard` (±`z_after_delete`
±`z_inner_tail_deleted`); otherwise the position is canonicalized at once:
`cursor_sibling_right` (a step to the next record) or that same eof state.

**L-7 — Structural events rewrite the stacks wholesale.** A root split
lifts every cursor's stack by one level, shifting the whole `top+stash`
extent ("never trusting the stored height"); a root collapse lowers it
(`top−=1`, `top<0` → poor); a merge moves the cursor off the vanishing page
(`ki+=dst_nkeys`, the parent slot taken from the merge cursor) and
decrements the right neighbours; node_move relocates the cursor standing
exactly on the moved node. All adjustments are inline loops over
`txn->cursors[dbi]` filtered by `is_related`; `stash` parks levels during
structural work (`cursor_enroot`/`cursor_undo_enroot`).

**L-8 — A cursor outlives a transaction.** At the end of a transaction the
cursor object is not destroyed: it is unbound and made poor ("kept
cursors"), resumable via `mdbx_cursor_renew`/`bind`. Entering a nested
transaction: a lazy shadow snapshot of all fields (`cursor_shadow`); the
child's commit keeps the position acquired in the child and restores only
the parent binding; the abort restores the snapshot wholesale.

## 4. States observable through the API

States are defined by their **probe signature** (section 1) — that is their
only API-visible definition; the internal encoding is given for the
implementer.

| Code | Probe signature | Internally | Arises |
|---|---|---|---|
| `U` | every probe `EINVAL` | `ready4dispose`, unbound | `mdbx_cursor_create` before bind |
| `U#` | `mdbx_cursor_copy` refuses (`EINVAL`) | unbound after a transaction end | commit/abort with a live cursor (L-8) |
| `N` | `eof=T`, GC=`ENODATA`, NEXT and PREV are records | `z_fresh` | create/bind/reset |
| `P` | `eof=T`, all three `ENODATA`, first=last=T | poor | after emptying a tree / errors; indistinguishable from H on a one-page tree by probes (`P-or-H`) |
| `H` | `eof=T`, GC=`ENODATA`, NEXT=`ENODATA` | `z_hollow`, warm stack | a miss of the exact search (SET/SET_KEY/GET_BOTH) |
| `R` | `eof=F`, GC=a record | plain/edge | successful positioning |
| `E` | `eof=T`, GC=a record, NEXT=`NOTFOUND`, PREV≠GC | `z_eof_soft` | stepping past the last record |
| `Xa` | `eof=T`, GC=`NOTFOUND`, NEXT=`NOTFOUND`, PREV=a record | `z_eof_soft|z_eof_hard`, `ki==numkeys` | a SET_RANGE/LB/UB miss past the end |
| `Xa-ed` | like `Xa`, but GC=`ENODATA` | the same on a dup couple (fresh inner) | the same operations on DUPSORT |
| `Xb` | like `Xa`, but PREV==GC | past the end with the physical position on the former last slot | deleting the last record of the table; a UB miss from the last record |
| `D` | `eof=F`, GC=a record, NEXT==GC | `z_after_delete` | deleting the current record (the position is on the next one) |
| `D0` | like N, NEXT/PREV=`NOTFOUND` | poor + `z_after_delete` | a delete that emptied the table |

The value axis (DUPSORT, a suffix to `R`/`E`/`D`/`Xb`): `Vs` — a single
value; `V1` — the first; `Vm` — a middle one; `Vn` — the last; `Vd` — the
position on the next value after a delete; `Vt` — `z_inner_tail_deleted`
(past the value tail; a repeated del is a no-op); `Vx` — the inner's single
past-the-tail state after an EQUAL miss among multi-values.

## 5. Transition tables per family

Each table exhausts the «pre-state × argument» matrix — cells derived from
the laws are marked «(L-N)»; the others are stated explicitly. The full
measured matrices live in the `mechanics-measure` log (`CM|op=…`), 0
unmatched.

### 5.1 `GET_CURRENT`

| Pre-state | Outcome |
|---|---|
| `R`, `E`, `Xb`, `D` (±V*) | the current record; the state unchanged (L-1: the position is readable) |
| `H`, `P`, `N`, `D0` | `MDBX_ENODATA` (L-1: hollow) |
| `Xa`, `Xa-ed` | `MDBX_NOTFOUND` / `MDBX_ENODATA` respectively — the position is past the end |
| `Vx`/`Vt` | `MDBX_NOTFOUND` — the position is past the value tail; from `Vt`/`D` on the last value GET_CURRENT advances to the next record (the L-3 swallow) |

### 5.2 Absolute search: `SET`, `SET_KEY`, `SET_RANGE`

| Situation | Outcome | |
|---|---|---|
| key found | `MDBX_SUCCESS`, state `R` (±V*: on the first/given value) | L-2 |
| exact miss (no such key, a greater one exists) | `SET`/`SET_KEY`: `NOTFOUND`, `H`; `SET_RANGE`: positioned on the greater one, `SUCCESS` | L-2/L-6 |
| miss past the end (no greater keys) | `SET`/`SET_KEY`: `NOTFOUND`, `H`; `SET_RANGE`/LB/UB: `NOTFOUND`, `Xa`/`Xa-ed` | L-2, L-6 |
| empty table | `NOTFOUND`, state `N`/poor | L-1 |
| `key==NULL`, `key>maxkey` | `MDBX_EINVAL`, the state unchanged | L-1 |

### 5.3 `GET_BOTH`, `GET_BOTH_RANGE` (DUPSORT only)

| Situation | Outcome |
|---|---|
| the pair found | `SUCCESS`, `R` on the given value (GBR — on the first ≥ the given one) |
| the key exists, the value does not (GBR) | `SUCCESS` on the first > the given one, or `NOTFOUND` (past the dupset tail) |
| the pair/key not found | `NOTFOUND`, `H` |
| a non-DUPSORT table | `MDBX_INCOMPATIBLE` |
| `data==NULL` | `EINVAL` |

### 5.4 `FIRST`, `LAST`

| Situation | Outcome |
|---|---|
| empty table | `NOTFOUND`, poor (L-1) |
| otherwise | `SUCCESS`, `R`·first/last value; `LAST` leaves the readable-eof mark (`E` — bring with eof, L-2); every pre-state is overwritten |
| `E`+`LAST` | stays `E` |

### 5.5 Relative: `NEXT`, `NEXT_DUP`, `NEXT_NODUP`, `PREV`, `PREV_DUP`, `PREV_NODUP`

| Pre-state | Forward (NEXT*) | Backward (PREV*) |
|---|---|---|
| `N` (`z_fresh`) | degenerates to FIRST (L-3) | degenerates to LAST (L-3) |
| `P`/`H` without `z_after_delete` | `ENODATA` (L-3) | `ENODATA` (L-3) |
| `D`/`D0` (poor+after_delete) | the swallow: `NOTFOUND` (L-3) | — |
| `E`/`Xa`/`Xa-ed`/`Xb` (eof) | `NOTFOUND` without moving (L-2) | `E`/`Xb`: PREV → the second-to-last / the same record; `Xa`: re-entry into the last one (L-2) |
| `R` (±V*) | the next position along the axis: SUCCESS; the end of the axis → `NOTFOUND` + an eof state (L-2, L-4) | the previous position along the axis; from the first → `NOTFOUND` keeping the position |
| `*_DUP` at the dupset boundary | `NOTFOUND` (L-4) | symmetric (L-4) |

After forward moves `z_eof_hard` is cleared while `ki` is inside the page
(L-2). `NEXT_NODUP`/`PREV_NODUP` ignore the inner cursor (L-4).

### 5.6 `FIRST_DUP`, `LAST_DUP` (DUPSORT)

Require `data!=NULL` (`EINVAL`). A non-filled cursor → `ENODATA` (measured:
from `H`/`N`/`Xa` — `ENODATA`; from `R.V*` — a move to the first/last
value, `SUCCESS`).

### 5.7 `GET_MULTIPLE`, `NEXT_MULTIPLE`, `PREV_MULTIPLE`, `SEEK_AND_GET_MULTIPLE`

Only `MDBX_DUPFIXED` tables, otherwise `MDBX_INCOMPATIBLE`. `GET_MULTIPLE`
returns a page of values wholesale (`data` = the array), the cursor lands
on the last element of the batch; `NEXT_MULTIPLE` = a `NEXT_DUP` step + the
batch; `PREV_MULTIPLE` — a step to the previous dupfix page. A non-filled
cursor → `ENODATA`. `SEEK_AND_GET_MULTIPLE` = `SET` + the batch (`key` is
required). A zero `data->iov_len` → `BAD_VALSIZE`.

### 5.8 `SET_LOWERBOUND`, `SET_UPPERBOUND`

`SET_LOWERBOUND`: positioned on the first pair ≥ the given one; an exact
match → `SUCCESS`, otherwise — positioned on the next pair and
`MDBX_RESULT_TRUE` (L-2 plus the code refinement). A miss past the end →
`NOTFOUND`, `Xa`/`Xa-ed`. `SET_UPPERBOUND`: the first pair > the given one;
found → `SUCCESS`; not found → `NOTFOUND` (`Xa`/`Xb`); a match → a `NEXT`
step with its outcome. The inner value search is skipped when `data==NULL`
(the LOWERBOUND semantics; otherwise it would be a `BAD_VALSIZE`).

### 5.9 `TO_KEY_*` — doubtless positioning by key

Never an error on a missing key: the cursor lands on the nearest key
satisfying the bound; `NOTFOUND` — only when no key satisfies it at all.

| Bound | found==key | seek gave a greater one | seek NOTFOUND |
|---|---|---|---|
| LESSER_THAN | `PREV_NODUP` | `PREV_NODUP` | `PREV_NODUP` |
| LESSER_OR_EQUAL | stays | `PREV_NODUP` | `PREV_NODUP` |
| EQUAL | stays | `NOTFOUND` | `NOTFOUND` |
| GREATER_OR_EQUAL | stays | stays (SUCCESS) | stays |
| GREATER_THAN | `NEXT_NODUP` | stays (`SUCCESS`) | stays |

### 5.10 `TO_EXACT_KEY_VALUE_*` (DUPSORT; the key must match exactly)

The `SET_KEY` must hit exactly; then the inner value seek:

| Inner outcome | LESSER_THAN | LESSER_OR_EQUAL | EQUAL | GREATER_OR_EQUAL | GREATER_THAN |
|---|---|---|---|---|---|
| the exact value | `inner_prev` | stays | stays | stays | `inner_next` |
| inexact (a greater value exists) | `inner_prev` | `inner_prev` | `NOTFOUND`+Vx | stays | stays |
| past the dupset tail | `inner_prev` | `inner_prev` | `NOTFOUND`+Vx | `NOTFOUND` | — |

A lonely key (no dupset): a pure comparison of the current value without
movement. An `EQUAL` miss normalizes the inner cursor to the single
past-the-tail state: `ki==numkeys`, `z_eof_soft|z_eof_hard` (L-6).

### 5.11 `TO_PAIR_*` (DUPSORT; bounds over pairs)

`SET_RANGE` + the inner seek; the relative steps are `NEXT`/`PREV` (they
cross key boundaries):

| Inner outcome | *_LESSER_THAN | *_LESSER_OR_EQUAL | *_EQUAL | *_GREATER_OR_EQUAL | *_GREATER_THAN |
|---|---|---|---|---|---|
| the exact pair | `PREV` | stays | stays | stays | `NEXT` |
| inexact | `PREV` | `PREV` | `NOTFOUND`+Vx | `NEXT` | `NEXT` |
| NOTFOUND | `PREV` | `PREV` | `NOTFOUND`+Vx | `NEXT` | `NEXT` |

A lonely key: a value comparison, an `outer_prev/next` step when the bound
is not met. The EQUAL-miss normalization — as in 5.10 (L-6).

### 5.12 `mdbx_cursor_put` — post-states

| Situation | Outcome |
|---|---|
| inserting a new key (UPSERT/NOOVERWRITE/APPEND) | `SUCCESS`, `R` on the inserted record; `z_after_delete` cleared; APPEND requires a key past the current last one (otherwise `EKEYMISMATCH`), the position is prepared at `ki==numkeys` (L-6) |
| a replace of the same size (CURRENT/UPSERT) | `SUCCESS`, the position kept (L-5: a replace does not move) |
| CURRENT with a different size / a DUPSORT value | a delete + an insert: as a delete, then as an insert |
| NOOVERWRITE on an existing key | `MDBX_KEYEXIST`, positioned on the existing record |
| an insert with a page split | the position on the inserted record (on the sister or with new ancestors — L-7) |
| an error | `MDBX_TXN_ERROR`, poor |

### 5.13 `mdbx_cursor_del` — post-states

| Situation | Outcome |
|---|---|
| deleting a record that has a successor | `SUCCESS`, `D` (L-3, L-5); the position is physically on the next record |
| deleting the last record of the table | `SUCCESS`, `Xb` — past the end, PREV returns the former last one (L-6; measured) |
| deleting the only record of a page → merge/rebalance | as above after the L-7 corrections; `D` or `Xb` |
| a delete that emptied the table | `SUCCESS`, poor (the `D0` class); every cursor of the table poor+`z_after_delete` (L-7) |
| DUPSORT: deleting a value of a multi-value | `R` on the next value; the cursors to the right get an inner `ki−1` |
| DUPSORT: deleting the last value of a key | `Vt` (`z_inner_tail_deleted`); a repeated del — a `SUCCESS` no-op; GET_CURRENT moves on to the next key |
| DUPSORT: `ALLDUPS` | as deleting the whole key |
| a non-filled cursor | `ENODATA`; from eof-hard — one forward-step attempt, then `ENODATA` |
| the Vt state | a `SUCCESS` no-op |

### 5.14 The rest

`mdbx_cursor_delete_range(begin,end,including,&n)` — a mass delete between
the positions of a cursor pair (cuts out whole pages); `ENODATA` when
either of the pair is not positioned or begin is after end; the other
cursors are adjusted by the common rules L-5–L-7.
`mdbx_cursor_get_batch` — non-DUPSORT only (`INCOMPATIBLE`); `FIRST`
always rewinds, `NEXT` continues from the current position; the end of the
table — `MDBX_RESULT_TRUE`; eof → `NOTFOUND`/`ENODATA`.
`mdbx_cursor_scan/scan_from` — positioning per 5.9–5.11 + a predicate;
`mdbx_cursor_scroll/distance/distribute` — require a position (`ENODATA`),
eof-hard counts as +1 in a distance; `mdbx_estimate_move/distance` — cursor
clones, the outcomes of the corresponding operations.

## 6. Tracking during structural events

All adjustments are inline loops over the `txn->cursors[dbi]` list, filtered
by `is_related` (`base->top <= scan->top && base != scan`); for a couple,
the outer or the inner half is processed. Clone cursors register in the
list temporarily and must unregister on every exit (INV-CC4/CC5).

| Event | The adjustment rule for a foreign cursor | Anchor |
|---|---|---|
| a root split | the whole stack (over `top+stash`) is shifted up; `ki[0]` → the boolean "the child is right of the point" (0/1); `top+=1` | `page-split.c:page_split` |
| a leaf/branch split | a cursor on the split page with `ki>=the split point` moves to the sister (`ki−=n`), the ancestors are copied from the clone; right of the insertion point — `ki+1` (a replace-insert does not move); at the parent level `ki+1` right of the new entry | the same |
| a merge (a page vanishes) | a cursor on the vanishing page: the page = the destination, `ki+=dst_nkeys`, the parent slot = the merge cursor's slot; right of the merge point in the same parent: `ki[top−1]−=1` | `tree-ops.c:page_merge` |
| an empty root | every cursor of the table: poor + `z_after_delete`; the tree is zeroed | `tree-ops.c:tree_rebalance` |
| a root collapse | the stack down one level over `top+stash`, `top−=1`, `top<0` → poor | the same |
| a borrow/node_move | a cursor standing exactly on the moved node is relocated (`pg`=the destination, `ki`=the destination slot, the parent `ki` ±1); right of the moved node on the source page — `ki−1`; right of the insertion point on the destination page — `ki+1` | `tree-ops.c:node_move` |
| put: a DUPSORT sub-page grows | the cursors pushed past the sub-page tail: the single eof state + `z_after_delete` (L-6) | `cursor-mut.c` |
| del: a DUPSORT sub-page shrinks | those past the tail: the single eof state + `z_after_delete`; the inner ones past the tail: `z_inner|z_eof_soft|z_eof_hard|z_inner_tail_deleted` | `cursor-mut.c` |

## 7. Lifecycle and nested transactions

- `create` → `U`; `bind`/`open` → registration in `txn->cursors[dbi]`,
  state `N` (`z_fresh_mark`); a repeated `bind` into the same txn+DBI pair
  is a no-op.
- `reset` → `N`; `unbind` → unlink from the list + poor, `ready4dispose`
  (the DBI is remembered for `renew`); `close`/`close2` — unbind and
  freeing; closing inside a nested transaction is deferred (`wait4eot`).
- The end of a transaction: every DBI's cursor list is drained; each cursor
  gets `drown` + `ready4dispose` (L-8). The object memory is freed only by
  `close*` or `mdbx_txn_release_all_cursors_ex`.
- A nested transaction: the shadow snapshot is taken lazily — at the first
  touch of the DBI (`dbi_check`) — and copies all the fields of the outer
  and inner cursors; the live cursor switches to the nested transaction.
  The child's commit: the position is kept, the binding returns from the
  shadow. The abort: `*cursor = *shadow` — a full restoration. Cursors
  bound only to the parent and untouched by the child get no shadow.
- Read transactions: a cursor is reused by `mdbx_cursor_renew` after
  `mdbx_txn_reset`.

## 8. The contract (brief rules for the user)

1. The cursor state is always expressed by the probe set; the admissibility
   of an operation follows from the state's zone (L-1), not from history.
2. A failed positioning never damages the cursor: an exact miss leaves a
   warm hollow, a miss past the end leaves a readable eof; a backward move
   from beyond the end is always possible (L-2).
3. A relative move is one step; after a delete the first move is swallowed;
   `NOTFOUND` after a delete means "no more records", `ENODATA` means
   "there was no position" (L-3).
4. DUPSORT: the values are the second level of movement; `*_DUP` stops at
   the dupset boundary; `NODUP` ignores the values (L-4).
5. Mutations never move foreign positions — at most they mark them
   (`after_delete`, `ki±1`) and canonicalize the past-the-tail (L-5, L-6).
6. Structural rebuilds (split/merge/rebalance) are transparent: a cursor
   position keeps pointing at the same record (L-7).
7. A cursor outlives a transaction: after its end it is unbound and poor,
   fit for `renew`/`bind`; inside a nested one — the commit carries the
   position over, the abort rolls it back (L-8).
8. Every operation returns an exact code: `SUCCESS`/`NOTFOUND`/`ENODATA`/
   `RESULT_TRUE`/`EINVAL`/`INCOMPATIBLE`/`EKEYMISMATCH`/`KEYEXIST` — the
   semantics of each is pinned by the tables of section 5.

## 9. Verification

- **Measurement**: `ctest -R '^mechanics-measure$'` prints the `CM|` lines —
  the full «operation × pre-state × argument → outcome/state» matrix (22 179
  lines, 0 unmatched states). The tables of section 5 are checked against
  this log.
- **Test derivation**: every row of the tables is a test postcondition: a
  pre-state recipe (as in the harness) → the operation → an assert on
  `(rc, ret, the probe set)`. The scenario generator: enumerate the table
  rows over the state vertices (stateful model-based testing).
- **Re-implementation**: sections 2–3 define the structure and the laws;
  sections 5–6 define the behaviour sufficient for an independent
  implementation; the code serves only as anchors.
- The rules R1–R5 ([libmdbx-invariants.md](libmdbx-invariants.md) §5) and
  PAIR-N6/N7, INV-CC4/CC5 (§7) remain in force; any change to a table of
  this document requires re-running the measurer and updating the log in
  the same PR.
