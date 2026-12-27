# Testing Guideline

> Design rules for FlashDB's tests, shared by authors and reviewers.
> See `AGENTS.md` and `.github/copilot-instructions.md` for the process rules.

## 0. Why "cover every scenario" is unreachable

Three infinities stack up:

| Source | Manifestation |
|---|---|
| Input space | value length, key names, API sequence length |
| Environment and timing | the exact power-loss instant; ageing, temperature, write cycles |
| Fault shapes | any bit-flip combination, any erase interruption point |

So every claim of "100% coverage" implies a **truncated world**. The only question is
whether that truncation is **declared** or not.

## 1. Nine principles

### 1. The root cause of divergence is a missing equivalence relation

When scenarios feel infinite, you usually have not found the discriminant yet.
Once you have it, a whole class collapses into one dimension.

> Example: for KVDB layouts, `pos(Y) < pos(X)` (is the new record scanned before the
> old copy?) turns "every sector state × cursor position" into one inequality.

### 2. Coverage must be layered; only guarantees deserve 100%

| Layer | Can reach 100% | Catches |
|---|---|---|
| statement / branch / MC/DC | ✅ | code never executed |
| equivalence classes + boundaries | ✅ | threshold defects |
| state / transition (N-switch) | ✅ for finite N | multi-step defects |
| fault-model coverage | ✅ once declared | power loss, media, concurrency |
| **declared guarantees** | ✅ **the real target** | anything the user can observe |

Stop asking "are all scenarios covered"; ask "**which guarantees do I declare, and does
each have a checker**".

### 3. Replace scenarios with invariants

A property is a predicate, not a test case. One `∀ power-loss instant t` property covers
infinitely many scenarios.

```
∀ t: after init, every committed key holds a value from {values written before t},
      and a committed key must not disappear
```

### 4. Buy approximate completeness with covering arrays

Pairwise coverage (every pair of parameter values) catches most defects at a fraction of
the cost; use t=3 when stronger. What matters is that it yields a **guarantee**
("t=3 covering array, k rows"), not "we tried a lot".

### 5. Replace coverage proofs with falsification strength

Testing shows presence, not absence. Measure it:

- **mutation testing** — every surviving mutant is one missing test;
- **revert gate** — reverting a verified fix must turn the suite red.

For "delete one `return`" defects, nothing else works.

### 6. Formal methods only for the small core (two tracks)

Do not formalise the whole project. Prove the core state machine with TLA+/CBMC
(inside the model) and use property/combinatorial testing around it.

### 7. Declare the domain and the uncovered part

Use the three-part statement in §5 instead of "we tested a lot".

### 8. Eliminate dynamic knowledge by observation, expose static knowledge by self-checks

| Kind | Examples | Approach |
|---|---|---|
| dynamic | write sequences, allocation decisions | **do not model it**; observe the artefact (e.g. image diff) |
| static | struct layout, field offsets, status order | runtime self-check + contract assertions so drift fails loudly |

> Anti-example: the tests mirror `struct kv_hdr_data` by hand but missed the compiler
> padding, so at `FDB_WRITE_GRAN` = 1/8 the size is wrong (18 vs 24, 24 vs 32). Nobody noticed.

### 9. A failure is a coordinate, not a story

A failure must identify one cell, e.g. `(fault=half_header, sector=2, offset=0x30)`.
Bug reports carry coordinates; regression runs only that cell.

## 2. Glossary

| Term | Meaning |
|---|---|
| **test oracle** | the mechanism that decides whether a run is correct |
| **oracle problem** | how to decide when the expected result is unknown |
| **property / invariant checking** | property-based testing |
| **reference model** | the expected data kept in RAM |
| **differential testing** | two implementations/paths cross-check each other |
| **metamorphic testing** | relations that must hold between inputs and outputs |
| **equivalence partitioning** | collapse the input space into finite classes |
| **partition testing** | the sub-field |
| **coverage / test adequacy criteria** | "how much testing is enough" |
| **state / transition (N-switch) coverage** | state-machine coverage |
| **state space exploration** | enumerate reachable states using the real code |
| **BFS** | breadth-first search, yields shortest witnesses |
| **mutation score** | fraction of mutants killed |
| **coverage regression gate** | a previously covered cell disappearing fails CI |

> Note: equivalence partitioning is not a silver bullet. With poor partitions, partition
> testing can be worse than random testing (Duran & Ntafos 1984; Hamlet & Taylor 1990).
> Every partition must correspond to an **observable defect discriminant**.

## 3. Handbook

### 3.1 New feature

1. Write down what it **guarantees** to the user;
2. Give every guarantee an invariant or an oracle;
3. Find the **discriminant** that decides behaviour, then partition on it;
4. Derive boundaries from every numeric comparison in the code (±1);
5. Name cases after the issue/feature, register them in `UTEST_UNIT_RUN`, verify all six
   write granularities.

### 3.2 Fixing a bug

1. Write the reproducing case first (it must fail before the fix, with a fixed failure point);
2. Add its coordinate to the coverage matrix;
3. Then change the implementation;
4. Ask which **other cells share the same discriminant** and fix them too — otherwise it is
   whack-a-mole.

### 3.3 Reviewing a PR

1. Does every `src/` change ship a `tests/` change, with the new case registered?
2. Does the case actually fail before the fix (ask for evidence)?
3. Are the domain and the uncovered part declared?
4. Were all six `FDB_WRITE_GRAN` values verified (locally runnable)?
5. Any new hand-mirrored struct or magic offset (should self-check)?

### 3.4 Choosing a suite

| You are ... | Go to |
|---|---|
| adding a feature | 4.1 invariant table, then a case in `fdb_kvdb_guarantee_tc.c` |
| fixing a bug | the failing case first, in the suite that owns the layer the bug lives on |
| unable to name the layout that triggers a defect | `fdb_kvdb_explore_tc.c`, which walks the reachable layouts for you |
| changing a KV or sector header layout | `fdb_test_kit`'s `tkit_hdr_size_check()`, so the cases fail instead of computing wrong addresses |
| touching TSDB | `fdb_tsdb_guarantee_tc.c` for the guarantees, `fdb_tsdb_tc.c` for the plain scenarios |
| reviewing someone else's work | 3.3 |

The boundary of each suite is declared in its own file header: read it before
adding a case, so a failure lands in the suite that owns the layer.

### 3.5 Revert gate

A case that has never been seen to fail proves nothing, so every fix is paired
with a gate that reverts it and requires the case to go red. The gates are
declared in `.github/revert-gates.txt`, one line per fix:

```
<name>|<commit subject>|<testcase>|<unit>
```

The script does the rest: `.github/scripts/revert_gate.py` reverts the commit,
builds, runs the suite under QEMU and judges the log. It is run by hand, not in
CI: one gate costs a build plus a full utest run, so the list stays short and is
run when a fix or its case is touched.

```
python3 .github/scripts/revert_gate.py --only max-name-length \
    --bsp ../AutoTestBsp --runner ../UtestRunner
```

Three verdicts:

| Verdict | Meaning |
|---|---|
| `HOLD` | the case failed, or the target went down inside it: the defect is caught |
| `MISS` | the case still passes, or it does not even run: it does not guard the defect |
| `ERROR` | the commit is not in history, the reverted tree does not build, or the run produced no log |

Three details decide whether the gate is honest:

- the judge cuts the log at every result line, because one boot runs the same
  case twice (`utest_run` matches both `x` and `x.y`); otherwise an assertion
  from one run could be paired with a result from the other;
- "started and never reported a result" counts as a hold only when the target
  printed something after the start, so a harness hiccup is not mistaken for a
  caught defect;
- a missing key must stay a failed assertion. utest keeps running after an
  assertion fails, so `uassert_str_equal(fdb_kv_get(...), ...)` calls `strcmp()`
  on a NULL and turns the failure into a data abort, losing every later case.

Declare a gate in the same PR as its fix, never before: the commit subject has
to exist before the gate can resolve it.

## 4. Three templates

### 4.1 Invariant table

| ID | Statement | Checker |
|---|---|---|
| I1 | a committed key must stay readable after reboot | `tests/...` |
| I2 | a read value must belong to the key's write history | `tests/...` |

### 4.2 Coverage matrix

Declare what was enumerated before claiming what is covered:

| Dimension | Values | Reachable | Covered | Reason if not |
|---|---|---|---|---|
| write granularity | 1/8/32/64/128/256 | | | |
| layout class | `exp_cover_expected[]` | | | |

The layout class row is enforced by the explorers, not by prose. Both
`fdb_kvdb_explore_tc.c` and `fdb_tsdb_explore_tc.c` hash every class the search
reaches (`exp_state_hash()`, FNV-1a over the class fields) and compare the sorted
set with `exp_cover_expected[]`, chosen by `FDB_WRITE_GRAN`. The constants are
the matrix:

| `FDB_WRITE_GRAN` | 1 | 8 | 32 | 64 | 128 | 256 |
|---|---|---|---|---|---|---|
| KVDB classes reached | 31 | 31 | 38 | 53 | 42 | 69 |
| TSDB classes reached | 64 | 64 | 64 | 64 | 64 | 64 |

Both directions fail the case:

| Observation | Verdict |
|---|---|
| a class is reached that is not in the set | the matrix is stale: classify it, add it and its invariant, then refresh the constant |
| a class in the set is no longer reached | coverage regression: the search or the library stopped producing a layout it used to |

So a change that makes a new layout reachable cannot land without a reviewer
seeing the new class. The constant describes the *budgeted* prefix of the search
(`states_full=1` in the report says the budget cut it), therefore it is
regenerated whenever `EXP_MAX_STATES`, `EXP_MAX_DEPTH`, the action set or the
definition of a class changes: run the case and paste the `exp: cover` line it
prints, in the same commit, and say why in the commit body.

The write granularity row is covered the same way. CI runs the six
`FDB_WRITE_GRAN` values and one extra leg with `FDB_USING_READ_CACHE=1` (on top
of `FDB_WRITE_GRAN=1`), because the read cache is off by default and
`src/fdb_read_cache.c` is compiled away without it.

### 4.3 Falsification strength

| Means | Scope | Threshold | Current |
|---|---|---|---|
| mutation score | recovery/GC functions | ≥ 90% | |
| revert gate | every verified fix | must be red | `.github/revert-gates.txt`, see 3.5 |
| coverage matrix | reachable layout classes | new or lost class must be red | `exp_cover_expected[]`, see 4.2 |
| coverage | host-side gcov | reference only | |

## 5. Commitment statement template

```
1) Domain D: <sector count> × <fault classes> × <write sites> × <parameter boundaries> × <depth>
2) Assertion: for all d in D, invariants I1..In hold (checker locations)
3) Outside D: <uncovered scenarios> - not covered because <reason>
```

## 6. Anti-patterns

- replacing "which decisions are covered" with "we tried many boundary values"
- replacing semantic coverage with line coverage
- hand-mirroring a struct without a `sizeof` self-check
- adding only a case that passes, without proving it failed before the fix
- claiming six-granularity coverage while running one
- claiming power-loss testing after a bare `deinit → init`
- inventing terminology for existing concepts
- adding test-only fault-injection hooks in `src/` instead of constructing images in tests

## 7. References

| Topic | Reference |
|---|---|
| oracle problem | Barr, Harman, McMinn, Shahbaz, Yoo, *The Oracle Problem in Software Testing: A Survey*, IEEE TSE, 2015 |
| non-testable programs | Weyuker, *On Testing Non-Testable Programs*, The Computer Journal, 1982 |
| partition testing | Duran & Ntafos, IEEE TSE, 1984; Hamlet & Taylor, IEEE TSE, 1990 |
| coverage and adequacy | Zhu, Hall, May, *Software Unit Test Coverage and Adequacy*, ACM CSUR, 1997 |
| property-based testing | Claessen & Hughes, *QuickCheck*, ICFP, 2000 |
| mutation testing | DeMillo, Lipton, Sayward, 1978; Jia & Harman, IEEE TSE, 2011 |

> Names and years only; verify volume/issue/pages before citing formally.
