# S19 — Deadlists, livelists and destroy

| | |
|---|---|
| Revision | 2 |
| Status | draft |
| Needed by | M3 (creation rules: §3.1, §5.2, §5.3); M6 (everything else) |

## 1. Scope

A **deadlist** records, for one DSL dataset, the blocks that its previous
snapshot references and that the dataset itself no longer references. Every
DSL dataset (head or snapshot) has exactly one deadlist (S18 3.3, offset 64).
A **livelist** records the blocks born in a clone since it was created, so
that the clone can be destroyed without walking its block tree. A **bptree**
(background destroy tree) queues the block trees of destroyed datasets whose
blocks are freed afterwards (from the destroy txg on, §5.10.2).

This document covers:

- the deadlist object in its two forms (ZAP form and the old bpobj form), its
  header and its entries;
- exactly what a new deadlist contains when a pool, a filesystem, a clone or a
  snapshot is created, and the effect of feature `empty_bpobj`;
- which entry a killed block goes to, and how entries move when a snapshot is
  created or destroyed;
- livelists (feature `livelist`): structure, contents, condensing, removal,
  and the delete queue `com.delphix:deleted_clones`;
- dataset destroy: the synchronous form, the background form with the bptree
  (feature `async_destroy`), the livelist form, and the use of `free_bpobj`;
- the accounting identities that tie deadlists to the DSL records.

Left to other documents:

- bpobj format, bpobj merge and processing rules, the shared empty bpobj, the
  sizes U, C, X of a block pointer and the born/kill accounting equations: S16
  (§3, §5.8, §5.9);
- DSL directory and dataset records, special directories, snapshot chain:
  S18;
- ZAP encoding: S11; object types: S10; object directory entries: S08;
- bookmark records (whose creation txgs can be deadlist keys): S18 3.5;
- remap deadlists and the obsolete bpobj (device removal): S30. A remap
  deadlist uses the deadlist object format of §3.1;
- rollback (S18 §6.14); clone promotion and receive (which exchange
  deadlist objects between datasets): S18 and S24, later revisions;
- the other record changes of snapshot creation, snapshot destroy, user holds
  and `free_bpobj` processing: S18 §6.10, §6.12, §6.13;
- feature mechanics: S03.

## 2. Conventions

- Integers are unsigned 64-bit in the byte order of the containing block,
  unless stated otherwise. "Object" is a MOS object number; 0 means none.
- For a block pointer `b`: **a(b)** is its allocation birth (S16 §2, S07 4.4).
  U, C, X are as in S16 5.9.1. The sign of a bpobj entry is as in S16 3.2.
- For a DSL dataset X: X.prev, X.prev_txg, X.next, X.creation are the fields
  previous snapshot, previous snapshot txg, next snapshot and creation txg of
  S18 3.3. dl(X) is X's deadlist.
- **Chain of X**: the sequence X.prev, X.prev.prev, …, following previous
  snapshot until 0 (S18 4.2). It may leave X's directory through an origin.
- **Hex key**: lowercase hexadecimal without prefix or leading zeros; the
  integer 0 is written `0`.
- **space(L; K)** for a deadlist L and a set K of keys: the sums of the
  `bytes`, `comp`, `uncomp` header fields (S16 3.1) of the entry bpobjs of L
  whose keys are in K. Written as a triple (used, comp, uncomp).
- "The reference writer" is the behaviour of current software where the
  format allows a choice. Such statements are not format rules.

## 3. Structures

### 3.1 Deadlist object (ZAP form)

| Property | Value |
|---|---|
| Object type | 50 (DSL deadlist map); byteswap class ZAP |
| Bonus type | 51 (DSL deadlist map header) |
| Bonus length | 320 |
| Data | a ZAP (S11) of entries, below |
| Created as | a micro ZAP, no normalisation, initial data block size 512 (grows by S11 rules); one dnode slot, so nblkptr = 1 (S18 6.7 formula); indirect block shift 17 (writer default) |
| Written by a writer when | pool version ≥ 26 (including 5000) |

**Header (bonus buffer)**:

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 8 | uint64 | used | Σ `bytes` over the entry bpobjs (signed sum, see §6) |
| 8 | 8 | uint64 | comp | Σ `comp` over the entry bpobjs |
| 16 | 8 | uint64 | uncomp | Σ `uncomp` over the entry bpobjs |
| 24 | 296 | uint64[37] | reserved | 0 |

**Entries**:

| Part | Value |
|---|---|
| name | hex key of a txg `k` (the entry's **key**) |
| value | uint64 (integer length 8, count 1): the object of a bpobj (type 5, S16 3.1) — the entry's **bpobj** |

Unlike the hex-key maps of S18 2, the value is not equal to the key.

Properties of the entries:

- Keys are distinct (they are ZAP names). A reader parses each name as a
  hexadecimal number and orders entries by the numeric key, not by ZAP
  iteration order.
- An entry's bpobj is either a bpobj used by this entry only, or the pool's
  shared empty bpobj (`empty_bpobj`, S16 3.5). No bpobj other than the shared
  one is referenced by two entries or by two deadlists.
- Entry bpobjs are created with data block size 131072 and the header version
  of S16 3.1 for the pool at the time of creation (v2, or v3 while `livelist`
  is active). They may have sub-bpobjs (S16 3.3).
- A deadlist may have no entries.

### 3.2 Old form (plain bpobj)

In pools created before version 26, a deadlist is a single bpobj:

| Property | Value |
|---|---|
| Object type | 5 (bpobj) |
| Bonus | bpobj header, v0 or v1 (S16 3.1) |
| Data block size | 131072 |
| Contents | every block of the deadlist, in one list, without keys |

**Telling the forms apart.** A reader reads the object type of the object
named by the dataset's deadlist field: **5** means the old form, **50** the
ZAP form. Any other type is corruption.

- Upgrading a pool to version 26 does not convert existing deadlists. Old-form
  deadlists stay until the operations of §5.5 and §5.6 replace them.
- Space of an old-form deadlist: the bpobj header totals (v1), or the sums
  over its entries (v0). Space restricted to a birth range (a, b]: the sums
  over entries with a < a(e) ≤ b (S16 5.8.4).
- A writer of a pool of version ≥ 26 never creates a new old-form deadlist.

### 3.3 Livelist object

A livelist uses exactly the object format of §3.1 (type 50, bonus type 51,
bonus length 320, ZAP of hex keys → bpobj). Differences in content:

- it is named by the DSL directory ZAP entry `com.delphix:livelist` of a clone
  directory (S18 3.4), or by an entry of the delete queue (§3.4); never by a
  dataset;
- its entry bpobjs contain entries with the freed flag set (S16 3.2), so they
  have v3 headers (bonus length 56, field `freed entries`), except an entry
  that still references the shared empty bpobj;
- entry bpobjs of a livelist never have sub-bpobjs;
- the header sums are signed: freed entries subtract (S16 3.2).

### 3.4 Livelist delete queue (`com.delphix:deleted_clones`)

| Property | Value |
|---|---|
| Named by | object directory entry `com.delphix:deleted_clones` (S08 4.9) |
| Object type | 196 (0xC4, generic ZAP metadata); bonus none |
| Created as | micro ZAP, no normalisation, initial data block size 512 |
| Entries | name = hex key of a livelist object `L`; value = uint64 `L` |
| Exists | exactly while it has at least one entry |

### 3.5 Background destroy tree (bptree)

| Property | Value |
|---|---|
| Named by | object directory entry `bptree_obj` (S08), present exactly while feature `async_destroy` is active |
| Object type | 0xC3 (195, generic uint64 metadata) |
| Bonus type | 0xC3 |
| Bonus length | 40 |
| Data | array of 168-byte entries |
| Data block size | 131072 (entries may straddle block boundaries) |

**Header (bonus buffer)**:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | begin | index of the first entry still to be processed |
| 8 | 8 | end | index one past the last entry written |
| 16 | 8 | bytes | Σ U of the blocks still to be freed by all entries `[begin, end)` |
| 24 | 8 | comp | Σ C, same set |
| 32 | 8 | uncomp | Σ X, same set |

The tree is empty when begin = end. Both indices only increase while the
object exists; a new bptree starts with all five fields 0.

**Entry** `i` (begin ≤ i < end) occupies data bytes `[168·i, 168·i + 168)`:

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 128 | block pointer | root | the destroyed dataset's root block pointer (S18 3.3 offset 128), copied unchanged (checksum and fill kept) |
| 128 | 8 | uint64 | birth txg | only blocks with a(b) > this value are freed; 2^64 − 1 = entry finished (§5.10.3) |
| 136 | 8 | uint64 | resume objset | 0 if processing has not stopped inside this entry; otherwise 2^64 − 1 |
| 144 | 8 | uint64 | resume object | object number of the resume position |
| 152 | 8 | int64 | resume level | 0 |
| 160 | 8 | uint64 | resume block id | level-0 block id of the resume position |

Bytes 136–167 together are the **resume bookmark**; all zero means "start at
the beginning". Entries below `begin` may be holes or stale.

### 3.6 Where these objects are referenced

| Object | Referenced by |
|---|---|
| deadlist | DSL dataset record, offset 64 (S18 3.3); one per dataset |
| remap deadlist | dataset ZAP entry `com.delphix:remap_deadlist` (S30) |
| livelist | directory ZAP entry `com.delphix:livelist`, or the delete queue |
| entry bpobjs | deadlist or livelist ZAP values; sub-bpobjs of other bpobjs (§5.6), including of `free_bpobj` |
| delete queue | object directory `com.delphix:deleted_clones` |
| bptree | object directory `bptree_obj` |
| `free_bpobj` | object directory (S16 3.4) |

## 4. Constants

| Name | Value |
|---|---|
| deadlist object type / bonus type | 50 / 51 |
| deadlist header length | 320 bytes (3 fields + 37 reserved words) |
| old-form deadlist object type | 5 |
| pool version from which deadlists use the ZAP form and `free_bpobj`/`$FREE` exist | 26 |
| entry bpobj data block size | 131072 |
| bptree object type / bonus type | 0xC3 / 0xC3 |
| bptree header length | 40 bytes |
| bptree entry size | 168 bytes |
| resume objset of a destroyed dataset | 2^64 − 1 |
| bptree "entry finished" birth txg | 2^64 − 1 |
| delete queue object type | 0xC4 |
| feature `async_destroy` | `com.delphix:async_destroy` (refcount 1 while the bptree exists, else 0) |
| feature `empty_bpobj` | `com.delphix:empty_bpobj` (refcount = references to the shared empty bpobj, S16 3.5) |
| feature `livelist` | `com.delphix:livelist` (refcount = number of livelist objects, §5.9) |
| feature `bookmark_written` | `com.delphix:bookmark_written` (bookmarks that keep deadlist keys, §5.1) |

Reference-writer policy values (not format constants):

| Policy | Value |
|---|---|
| start a new livelist entry when the newest one has more live entries than | 500 000 |
| disable a clone's livelist when the share of its referenced space also referenced by the origin is at most | 75 % |

## 5. Algorithms

### 5.1 Keys and the bucket rule

**Key set.** For a dataset X with a ZAP-form deadlist, the keys of dl(X) are:

- K_chain(X) = { Y.prev_txg : Y in the chain of X } — that is X.prev.prev_txg,
  X.prev.prev.prev_txg, …, ending with the prev_txg (0) of the last snapshot
  of the chain; plus
- possibly creation txgs of bookmarks kept by feature `bookmark_written` (see
  below).

X.prev_txg itself is never a key of dl(X). If X.prev = 0, dl(X) has no keys.

**Range of an entry.** Let the keys be k_1 < k_2 < … < k_n. Entry k_i covers
allocation births in (k_i, k_{i+1}] for i < n and (k_n, X.prev_txg] for i = n.

**Bucket rule (one block).** A block `b` with a(b) ≤ X.prev_txg added to
dl(X) goes to the entry with the largest key k < a(b) (strictly less). A
deadlist with no key below a(b) is corrupt (a checker reports it).

**Bucket rule (whole entry).** An entry with key k taken from another deadlist
(§5.6 step 5) goes to the entry with the largest key ≤ k.

Consequences:

- Entry k holds blocks born after the snapshot whose creation txg is k (or,
  for k = 0, from the beginning) and up to the next key: they were born in one
  snapshot interval of the chain.
- A block born in txg c, the creation txg of snapshot S, belongs to S's
  interval (S.prev_txg, c]; it goes to the entry of key S.prev_txg, never to
  an entry keyed c.

**Bookmark keys** (feature `bookmark_written`). A bookmark whose record has
flags bit 0 set (S18 3.5, "words 5–10 valid") keeps its creation txg `t` as a
deadlist key:

- when a snapshot of head H is created, a key is added to H's new deadlist for
  each distinct creation txg `t` > H.prev_txg (the value before the snapshot)
  of such bookmarks of H (§5.5 step 4);
- when the snapshot at txg `t` is destroyed, keys `t` are not removed (§5.6
  step 7) while such a bookmark at `t` exists;
- when the last such bookmark at `t` is destroyed, there is no snapshot at
  `t`, and `t` < H.prev_txg, key `t` is removed (merge rule §5.4) from H's
  deadlist and from the clone heads of §5.6 step 7.

Extra keys only split ranges; the bucket rule and every identity of §6 hold
with them.

### 5.2 A new deadlist

**Allocation.** A new deadlist is a new object of §3.1 with header all zero
and no entries (pool version ≥ 26), or a new empty bpobj of §3.2 with block
size 131072 (pool version < 26).

**Empty entry.** "Adding key k with an empty entry" means: a ZAP entry
`hex(k)` → E, where E is

- the shared empty bpobj when feature `empty_bpobj` is enabled (its refcount
  +1; it is created with its directory entry when the refcount goes 0 → 1,
  S16 3.5); otherwise
- a new bpobj (type 5, data block size 131072, entries 0, all totals 0, no
  sub-bpobjs, header version of S16 3.1).

The deadlist header does not change. Adding a key to an old-form deadlist
does nothing.

**Clone of a deadlist up to txg m.** A new deadlist (allocated as above)
holding an empty entry for every key k of the source with k < m (m = ∞: every
key). Entry contents are never copied. If the source is in the old form, the
new deadlist (ZAP form when the pool version is ≥ 26) is instead given an
empty entry for Y.prev_txg of every snapshot Y in the chain starting at the
snapshot named by the operation (§5.5: the head's previous snapshot; §5.3: the
origin), i.e. the key set K_chain that the dataset receiving it will have.

### 5.3 Deadlists written by dataset creation

| Dataset | Deadlist written |
|---|---|
| dataset created with no origin (the `$ORIGIN` head D0 at pool creation; any dataset in pools of version < 11) | a new deadlist with no entries |
| dataset H created with origin snapshot O (every filesystem, volume and root dataset in pools of version ≥ 11, with O = `$ORIGIN@$ORIGIN`; every clone) | the clone, up to m = O.creation, of the deadlist of the head dataset of O's directory |
| snapshot S of head H | H's deadlist object itself (§5.5) |

**Pool creation** (S18 §6.5, version 5000). In the reference writer the DSL
is created before any feature is enabled (S18 §6.5 notes), so `empty_bpobj`
is not enabled and every empty entry gets its own bpobj (v2 header, 48 bytes,
since `livelist` is not active). Result at the end of txg 4:

| Dataset | Deadlist keys | Notes |
|---|---|---|
| `$ORIGIN@$ORIGIN` (S0) | none | the object D0 had before the snapshot |
| `$ORIGIN` head (D0) | `0` | clone of S0's (empty) deadlist plus key D0.prev_txg = 0 taken before the snapshot (§5.5) |
| root dataset R | `0` | clone of D0's deadlist up to O.creation = 1: key 0 < 1 |

So each entry key is `0`, each entry bpobj is a fresh empty bpobj, and each
header is zero. (S18 revision 3 states the same; see Q1.)

**Filesystems and volumes created later** (S18 §6.6): the deadlist is the
clone of D0's deadlist up to 1, i.e. one entry with key `0`. When
`empty_bpobj` is enabled the entry references the shared empty bpobj, so
creating the first such dataset makes `empty_bpobj` active.

**Clones** of snapshot O (txg o) in directory D_O with head H_O: one empty
entry for each key of dl(H_O) below o. Since keys of dl(H_O) below o are
exactly K_chain of the clone head (O and its chain), plus any bookmark keys
below o, the clone head satisfies §5.1. The clone's head blocks that it kills
and that were born ≤ o go into these entries (S16 5.9.3 case B).

The reference writer, when `livelist` is enabled and the origin is not
`$ORIGIN@$ORIGIN`, also creates a livelist for the clone (§5.9.1).

### 5.4 Changing entries

These are the only ways a ZAP-form deadlist changes. In all of them, "merge
bpobj B into entry e" means S16 5.8.2 with `e`'s bpobj as P and B as S, with
one addition: if e's bpobj is the shared empty bpobj and B is not, the ZAP
value of e is replaced by B and the `empty_bpobj` refcount −1 (B is attached
by reference, nothing is copied).

1. **Insert a block** `b` (with freed flag f, f only in livelists): find the
   entry e by the one-block bucket rule. If e's bpobj is the shared empty
   bpobj, first create a new empty bpobj (block size 131072), set e's value to
   it and decrement the `empty_bpobj` refcount. Append `b` to e's bpobj
   (S16 5.8.1). Header: used += s·U(b), comp += s·C(b), uncomp += s·X(b),
   with s = −1 if f, else +1.
2. **Add a key** k with an empty entry (§5.2). Header unchanged.
3. **Remove a key** k: let e' be the entry with the largest key below k (it
   must exist). Merge k's bpobj into e', remove ZAP entry k. Header
   unchanged.
4. **Remove an entry with its contents** k: remove ZAP entry k; header −=
   totals of k's bpobj; free k's bpobj and its sub-bpobj objects (S16 3.3),
   or decrement the `empty_bpobj` refcount if it is the shared one. The
   blocks listed are not freed by this step.
5. **Move entries to a bpobj** P (keys ≥ k): for each entry with key ≥ k in
   increasing key order: merge its bpobj into P (S16 5.8.2), header −= its
   totals, remove its ZAP entry.
6. **Merge another deadlist** M into this one: for each entry (k, B) of M:
   header += totals of B; merge B into the entry chosen by the whole-entry
   bucket rule; remove ZAP entry k from M. Afterwards M's whole 320-byte
   header is zeroed and M has no entries.
7. **Free a deadlist**: for each entry, free its bpobj (with sub-bpobj
   objects) or decrement the `empty_bpobj` refcount; then free the object.
   An old-form deadlist is freed as a bpobj. The listed blocks are not freed.

Old-form deadlists support only insert (append to the bpobj, S16 5.8.1) and
free; operations 2 and 3 do nothing on them.

### 5.5 Snapshot creation

Creating snapshot S of head H in txg t (all in t; S.creation = t, or 1 for
`$ORIGIN@$ORIGIN`), with p = H.prev_txg before the change:

1. S.deadlist = H.deadlist (the object moves to S unchanged; its keys are
   K_chain(S), since S.prev = H.prev).
2. H.deadlist = the clone of the old deadlist with m = ∞ (§5.2).
3. Add key p to H's new deadlist.
4. Feature `bookmark_written`: add keys for H's bookmarks after p (§5.1).
5. Then H.prev = S, H.prev_txg = S.creation, H.unique = 0 (S18 records).

After step 5, H's keys are K_chain(H) (= keys of S ∪ {p}). Nothing is
inserted into any deadlist and no space moves between deadlists. (Other
record changes at snapshot creation are in S18 §6.10.)

### 5.6 Snapshot destroy

Destroying snapshot S (S.children ≤ 1, no user holds; S18) in txg t, all in
one txg. Let D = S's directory, p = S.prev_txg, c = S.creation, P = S.prev
(possibly 0), N = S.next (the next snapshot of D or the head H).
**After branch point** means P ≠ 0 and P.next ≠ S (P is in another directory:
S is the oldest snapshot of a clone).

ZAP-form path (N's deadlist in the ZAP form):

1. N.prev = P, N.prev_txg = p. If P ≠ 0: if after branch point, S is replaced
   by N in P's next-clones ZAP; otherwise P.next = N.
2. If P ≠ 0 and not after branch point: P.unique += used of
   space(dl(N); keys k with P.prev_txg ≤ k < p) — blocks born after P.prev
   and up to p, killed between S and N: they become unique to P.
3. Let F = space(dl(N); keys k ≥ p) — blocks born after p (only in S),
   killed between S and N. Directory D: used, compressed, uncompressed −= F
   (used through breakdown[1], propagated by S16 5.9.6).
4. Move the entries of dl(N) with keys ≥ p into `free_bpobj` (§5.4 op 5).
   `$FREE`: used, compressed, uncompressed += F, breakdown[0] += F.used
   (S16 5.9.4). The blocks are freed by `free_bpobj` processing, in pass 1
   of t after this destroy or in a later txg (S18 §6.13).
5. Merge dl(S) into dl(N) (§5.4 op 6), then free dl(S) (§5.4 op 7). Because
   both deadlists now have keys K_chain(P) below p, entries merge one to one.
6. Feature `bookmark_written`: bookmarks of H between p and c have their
   freed-before-next fields (S18 3.5 words 8–10) increased by
   space(dl(N); keys k < bookmark txg) taken before step 4, and bookmarks at
   txg c lose flags bit 1. If any bookmark at c has flags bit 0 set, steps 7
   and 8 do not remove key c.
7. For every clone head C whose directory is listed in the clones ZAP of D
   with C's directory origin creation txg > c, remove key c from dl(C)
   (§5.4 op 3), and repeat recursively for the clones of those clones'
   directories.
8. If N is a snapshot: let N' = N.next. N.unique += used of
   space(dl(N'); keys k with p ≤ k < c) — blocks born in S's interval that
   N and S shared and that died after N. Then remove key c from dl(H) of the
   head H of D (§5.4 op 3).
9. If N is the head H: H.unique = H.referenced − (R_P − dl(H).used), where
   R_P = P.referenced, or 0 if P = 0. If H's effective refreservation R > u₀
   (u₀ = H.unique before), directory breakdown[4] and used decrease by
   min(H.unique − u₀, R − u₀).
10. Free the dataset's own objects and records (S18 §6.12.3).

After the destroy, keys of dl(N) are K_chain(N) and keys of dl(H) and of
the clone heads are again K_chain of each (§5.1).

Old-form path (N's deadlist in the old form; then S's is also old-form):

1. As step 1 above.
2. For every block `b` of dl(N), in the bpobj processing order of S16 5.8.3:
   if a(b) ≤ p, append `b` to dl(S); and if P ≠ 0, not after branch point and
   a(b) > P.prev_txg, P.unique += U(b). Otherwise free `b` at once
   (S16 5.5.1) and add (U, C, X) to a total F.
3. D: used, compressed, uncompressed −= F (breakdown[1]).
4. Exchange the deadlist objects of S and N, then free the object now held
   by S (the emptied former dl(N)).
5. Steps 8 (unique only; no key removal) to 10 as above.

### 5.7 Head destroy: common part

Destroying head H of directory D (no snapshots of D other than those before a
clone's branch point, no child directories; S18), in txg t:

- If H.prev ≠ 0 (every head in a pool of version ≥ 11): H.prev.children −= 1
  and H is removed from H.prev's next-clones ZAP and from the clones ZAP of
  H.prev's directory (version ≥ 26).
- dl(H) is freed (§5.4 op 7). Its entries hold only blocks born ≤ H.prev_txg,
  still referenced by H.prev, so none of its blocks are freed. For a
  non-clone, dl(H) holds no blocks (its only entry, key 0, is empty).
- H's blocks born after H.prev_txg are released by exactly one of §5.8 to
  §5.10, chosen in this order:
  1. D has `com.delphix:livelist` → livelist form (§5.9.4);
  2. else feature `async_destroy` is enabled → background form (§5.10);
  3. else → synchronous form (§5.8).
- The dataset record, directory record and their maps are freed (S18).

### 5.8 Synchronous destroy (pools without `async_destroy`)

1. In an earlier txg, H's flags bit 0 (inconsistent) is set and committed.
2. Then, in ordinary txgs, the objects of H's object set are freed; every
   block killed follows S16 5.9.3 (all have a(b) > H.prev_txg, case A).
3. In txg t, the remaining tree under H's root block pointer is walked and
   every block with a(b) > H.prev_txg is killed by S16 5.9.3 case A (intent
   log blocks are freed without accounting); then §5.7 completes in t.

A pool can be imported with a head left in state 1 or 2. The reference
software destroys, at import, every head with flags bit 0 set that has no
resumable-receive state (S18 3.4 `com.delphix:resume_*`).

### 5.9 Livelists

#### 5.9.1 Creation

When a clone directory C is created from snapshot O ≠ `$ORIGIN@$ORIGIN`
while feature `livelist` is enabled, in the creation txg:

- C is extended (S18 §6.8) and gets `com.delphix:livelist` → L, where L is a
  new deadlist-form object (§3.1) with no entries and zero header;
- the `livelist` refcount +1.

The livelist's origin txg is o = O.creation.

#### 5.9.2 Contents

For every block `b` with a(b) > o that is not embedded:

- when `b` is born in C's head: an **alloc** entry (freed flag 0);
- when `b` is killed in C's head (case A or case B of S16 5.9.3 alike): a
  **free** entry (freed flag 1).

The entries for txg t are added at the end of t's sync of the head, all
allocs of t before all frees of t, with the one-block bucket rule of §5.1
(largest key < a(b)).

Keys:

- if L has no entries when the head is synced in txg t, key t − 1 is added
  first (so the first key is normally C's creation txg − 1);
- the reference writer adds key t − 1 in pass 1 of txg t when the newest
  entry's entries − freed entries exceeds its policy value (§4).

So all entries for one block (same a(b)) are in one entry bpobj, and within
it every free entry of a block comes after an alloc entry of it.

**Live set** of one entry bpobj: match entries by DVA[0] (vdev and offset);
for each block, the alloc entries in excess of its free entries are live. A
free entry matches the nearest preceding unmatched alloc entry (several pairs
can exist for dedup and cloned blocks). The live set of L is the union over
its entries.

#### 5.9.3 Condensing and removal

- **Condense** (writer's choice): two adjacent entries k1 < k2, where k2 is
  not the newest entry, are replaced in one txg by a single entry k1 whose
  bpobj is a new bpobj holding the live alloc entries of both (plus any
  entries appended to them meanwhile, allocs and frees in order); entry k2 is
  removed (§5.4 op 4 for both old bpobjs; header totals change by the
  cancelled pairs). The reference writer condenses only when the combined
  live count is below its policy value.
- **Removal**: the livelist is freed (§5.4 op 7), the directory entry
  removed and the `livelist` refcount −1 when C (or the directory of C's
  origin) takes part in a promotion, or (reference writer policy) when the
  share of C's head's referenced space that is not usedbydataset falls to 75 %
  or below. A clone without a livelist is destroyed by §5.10 or §5.8.

#### 5.9.4 Clone destroy with a livelist

In the destroy txg t (with §5.7):

1. C's intent log is freed (S17).
2. If `com.delphix:deleted_clones` is absent, create the queue (§3.4) and its
   directory entry. Add hex(L) → L.
3. Remove `com.delphix:livelist` from C (C is freed anyway). The `livelist`
   refcount is unchanged.
4. Let (u, k, x) = L's header. C: used −= u, compressed −= k,
   uncompressed −= C.uncompressed (its whole value; embedded blocks are not in
   L), through breakdown[0]. `$FREE`: used += u, compressed += k,
   uncompressed += x, breakdown[0] += u.

H's block tree is not walked: blocks with a(b) ≤ o belong to O.

#### 5.9.5 Delete queue processing

In later txgs, for some livelist L in the queue:

- If L has entries: take the entry with the smallest key; in one txg, free
  every block of its live set (S16 5.5.1), with `$FREE` used, compressed,
  uncompressed −= U, C, X and breakdown[0] −= U per block; then remove the
  entry (§5.4 op 4).
- If L has no entries: in one txg, remove L's entry from the queue, free L
  (§5.4 op 7), `livelist` refcount −1; if the queue is now empty, remove the
  directory entry `com.delphix:deleted_clones` and free the queue.

### 5.10 Background destroy (feature `async_destroy`)

#### 5.10.1 Queueing (destroy txg t)

1. H's intent log is freed (S17).
2. If `async_destroy` is not active: refcount 0 → 1, create a bptree (§3.5,
   header zero) and add the directory entry `bptree_obj`.
3. Let (u, k, x) = D's used, compressed, uncompressed (H's refreservation was
   already set to 0, so u = H.unique when H's flags bit 2 is set). Append
   entry `end`: root = H's root block pointer, birth txg = H.prev_txg,
   bookmark zero. end += 1; bytes += u; comp += k; uncomp += x.
4. D: used, compressed, uncompressed −= (u, k, x) through breakdown[0];
   `$FREE`: += (u, k, x), breakdown[0] += u.

#### 5.10.2 Processing (the destroy txg or later txgs)

In pass 1 of each txg, after the txg's administrative changes (so possibly
in the queueing txg itself), the pool processes, in this order: `free_bpobj`
(S18 §6.13, S16 5.5.4), then, if `async_destroy` is active, the bptree from
entry `begin`:

- For an entry, every block pointer reachable from its root with a(b) > its
  birth txg is visited, children before parents (post-order); a block with
  a(b) ≤ birth txg is skipped with its whole subtree (S16 §6 parent births).
  Holes and redacted block pointers are skipped. Intent-log blocks are not
  visited (the log was freed at destroy time).
- Each visited block is freed (S16 5.5.1); the bptree header bytes, comp,
  uncomp −= U, C, X and `$FREE` used, compressed, uncompressed −= U, C, X,
  breakdown[0] −= U. Embedded block pointers free nothing and have U = C = 0,
  but their X is subtracted.
- When an entry is complete: begin += 1; its data bytes may be freed.
- When processing stops inside an entry (end of the txg's budget), its
  resume bookmark (§3.5) is written with the position of §5.10.3 and the
  entry stays at `begin`.
- When begin = end: in that txg the bptree is freed, `bptree_obj` removed,
  `async_destroy` refcount 1 → 0. Its header totals are then 0.

**I/O errors.** If an entry cannot be completed because blocks cannot be
read, its bookmark is kept, `begin` is no longer advanced, and each later
entry that completes gets birth txg 2^64 − 1 (no block qualifies), so that a
later retry does nothing for it. (Reference-writer leak mode: when all
background work is finished and `$FREE` still holds space, that space is
moved by a pure accounting change to the directory `$LEAK`, created under
the root on first use.)

#### 5.10.3 Resume order

A resume bookmark names a level-0 position (object o_r, block id j_r) in the
destroyed object set. To compare a block's position with it, map each
position to a canonical triple (obj, L0, lev), compared lexicographically
with lev in **decreasing** order:

- a block of object n ≠ 0 at level ℓ with block id j, in an object whose
  indirect block shift is s: (n, j · 2^(ℓ·(s − 7)), ℓ);
- a block of the meta-dnode (object 0) at level ℓ with block id j: the first
  object it describes, n₀ = j · 2^(ℓ·(s₀ − 7)) · (dnodes per meta-dnode data
  block), giving (n₀, 0, ℓ + 2^31).

A block whose whole subtree lies before the bookmark — i.e. the canonical
triple of (its object, its level, j + 1) compares ≤ the bookmark's triple —
was already freed and is skipped without being read. A block at exactly the
bookmark position is visited. When processing stops at an indirect block,
the bookmark is the first level-0 position below it:
j_r = j · 2^(ℓ·(s − 7)), level 0.

### 5.11 Worked examples

**Example 1 (pool creation and a new filesystem).** Pool created in txg 4
(creation txgs 1). dl(S0) = {}; dl(D0) = {0 → B1}; dl(R) = {0 → B2}; B1, B2
are distinct empty bpobjs with 48-byte headers. Later, with `empty_bpobj`
enabled, `pool/fs` is created in txg 100: dl(fs) = {0 → E}, E the shared
empty bpobj; `empty_bpobj` refcount 1, directory entry `empty_bpobj` → E.

**Example 2 (snapshots and kills).** Continue with `pool/fs` (head H,
prev_txg 1). Snapshot A in txg 200: dl(A) = {0}; dl(H) = {0, 1}, H.prev_txg =
200. Snapshot B in txg 300: dl(B) = {0, 1}; dl(H) = {0, 1, c8} (c8 = hex 200);
H.prev_txg = 300.

- In txg 250 (before B) a block with a = 150 was killed: dl(H) then had
  keys {0, 1}, so it went to entry 1; A.unique += U (150 > A.prev_txg = 1).
  It is now in dl(B) entry 1.
- In txg 350 a block with a = 220 is killed: entry c8 of dl(H); B.unique += U
  (220 > 200).
- In txg 350 a block with a = 150 is killed: entry 1 of dl(H); B.unique
  unchanged (150 ≤ 200: also in A).

**Example 3 (destroy A).** p = 1, c = 200, P = `$ORIGIN@$ORIGIN` (after
branch point), N = B. Step 2 is skipped. F = space(dl(B); keys ≥ 1) = the
a = 150 block killed in txg 250: moved into `free_bpobj`, D loses F,
`$FREE` gains F. dl(A) (key 0, empty) merges into dl(B) entry 0; dl(B) = {0}.
B.prev_txg = 1. N is a snapshot: B.unique += space(dl(H); 1 ≤ k < 200) =
entry 1 of dl(H) (the a = 150 block killed in txg 350, now only in B). Key c8
is removed from dl(H), merging into entry 1: dl(H) = {0, 1}. Check: chain of
H is B (prev_txg 1), `$ORIGIN@$ORIGIN` (prev_txg 0) → {1, 0}.

**Example 4 (clone).** Clone `pool/c` of `pool/fs@B` (o = 300) in txg 400.
dl(fs head) keys {0, 1, c8}; all are < 300, so dl(c head) = {0, 1, c8}, each
an empty entry. If the clone kills a block with a = 220, it goes to entry c8
of dl(c head); B.unique is unchanged (B.next ≠ the clone head) and no
breakdown transfer happens (220 ≤ o). With `livelist` enabled, the livelist
gets key 18f (= 399) at the clone's first sync in txg 400; a block born in
txg 410 and freed in txg 420 gives an alloc entry and later a free entry in
entry 18f.

**Example 5 (bptree entry).** Destroying `pool/fs` (non-clone, prev_txg 1,
D.used 1 048 576) queues entry 0 of a new bptree: bytes 0–127 root block
pointer, bytes 128–135 = 1, bytes 136–167 = 0; header begin 0, end 1,
bytes 1 048 576. After processing, begin = end = 1 and the object is freed.

## 6. Invariants and accounting identities

Structure:

- Every DSL dataset's deadlist field names an object of type 50 (or 5 in the
  old form). No deadlist object is named by two datasets. A livelist is named
  by exactly one clone directory or one queue entry, never by a dataset.
- For a ZAP-form deadlist of dataset X: its keys contain K_chain(X); every
  other key is the creation txg of a bookmark with flags bit 0 (§5.1); every
  key is < X.prev_txg (or there are no keys).
- Every block in entry k of dl(X) satisfies k < a(b) ≤ next key (or
  ≤ X.prev_txg), is referenced by X.prev and is not referenced by X.
- No two entries in the pool reference the same bpobj, except the shared
  empty bpobj; references to it = `empty_bpobj` refcount (S16 §6), counting
  deadlists, livelists and remap deadlists.
- The bptree exists exactly while `async_destroy` is active; begin ≤ end.
- `livelist` refcount = number of directories with `com.delphix:livelist`
  + number of entries in the delete queue.
- All blocks listed in deadlists, livelist live sets, `free_bpobj` and the
  bptree (blocks reachable from entries in [begin, end) with a(b) > birth
  txg, not yet freed) are allocated space (S16 §6).

Sums:

- Deadlist header: used = Σ bytes, comp = Σ comp, uncomp = Σ uncomp over the
  entry bpobjs (each bpobj total per S16 5.8.4, with signs in livelists).
- bptree header: bytes, comp, uncomp = Σ U, C, X over the blocks still to be
  freed by entries [begin, end).
- `$FREE` used (compressed, uncompressed) = `free_bpobj` totals + bptree
  header + Σ over queued livelists of the U (C, X) of their live sets
  (in leak mode, minus what was moved to `$LEAK`) (S16 §6).

DSL identities (for datasets in directories with flags bit 0, all at every
commit):

- **Head unique** (H's flags bit 2 set). H.unique = H.referenced −
  (P.referenced − dl(H).used), with P = H.prev (a snapshot of D, or the
  origin), and P.referenced = 0 if H.prev = 0. S16 5.9.2–5.9.3 keep it
  incrementally; §5.6 step 9 recomputes it.
- **Snapshot unique.** For a snapshot S of D with S.next = N:
  S.unique = used of space(dl(N); keys k ≥ S.prev_txg).
- **Snapshot space of a directory.** D.breakdown[1] = Σ over all datasets X of
  D (its snapshots and its head) of used of space(dl(X); keys k ≥ o), with
  o = D's origin creation txg if D is a clone, else 0.
- **Clone livelist.** The header used of livelist L = Σ U over the non-embedded
  blocks with a(b) > o referenced by the clone head (comp likewise; uncomp
  excludes embedded blocks). At destroy time (no snapshots, no children, no
  refreservation) this equals C.used and C.compressed.

Ordering:

- Every change of one snapshot destroy (§5.6), one snapshot creation (§5.5),
  one queueing step (§5.9.4, §5.10.1) and one processing step (§5.9.5,
  §5.10.2) is in a single txg; every intermediate committed state satisfies
  the invariants above.
- A block moves from a deadlist (or a destroyed head's tree) to `free_bpobj`,
  the bptree or a queued livelist in the same txg in which the referencing
  dataset record stops referencing it; it is freed from there only in a later
  txg (or the same txg's background processing), never twice.
- Before a block of a bptree entry is freed, the entry's bookmark or `begin`
  committed with it must exclude it from being visited again; both are
  written in the same txg as the frees.

## 7. Examples

To be filled from golden reference pools: the deadlists of `$ORIGIN`,
`$ORIGIN@$ORIGIN` and the root dataset of a new pool (keys, bpobj headers,
`empty_bpobj` state); a filesystem with three snapshots and kills in each
interval, before and after destroying the middle snapshot; a clone with a
livelist after writes and frees; a bptree during a background destroy (header
and one entry with a resume bookmark); the delete queue during a livelist
clone destroy. Each with the pool image and offset.

## 8. Open questions

| # | Question | Status |
|---|---|---|
| Q1 | S18 §6.5 says D0's deadlist after pool creation holds one entry with key **1**, and that a dataset created from `$ORIGIN@$ORIGIN` gets a deadlist with **no** entries. The rules of §5.2–§5.5 give key **0** for D0 (D0.prev_txg is 0 when it is snapshotted) and therefore one entry with key 0 for the root dataset and every later non-clone filesystem or volume. Confirm on a golden pool. | answered: S18 revision 3 corrects §6.5 and §6.6 (golden-pool confirmation remains S18 Q5) |
| Q2 | §5.3: with `empty_bpobj` enabled, every new filesystem's key-0 entry references the shared empty bpobj, so the feature is active on almost every pool. Confirm the refcount on a golden pool (number of key-0 entries plus other empty entries). | open |
| Q3 | §6 identities for snapshot unique and `usedbysnapshots` are derived from the update rules, not checked on golden pools. A checker should verify them on pools with clones, bookmarks and old-form deadlists before relying on them. | open |
| Q4 | Old-form deadlists: confirm on an upgraded golden pool (created at version < 26, upgraded) that §5.6's old-form path and the regeneration in §5.2 produce the stated key sets. | open |
| Q5 | §5.10.3 resume order: the meta-dnode mapping uses s₀, the meta-dnode's indirect block shift, and "dnodes per data block" = data block size / 512. Confirm that blocks of the object-set root's other dnodes (user/group/project accounting objects, S09) are ordered after all regular objects and are covered by the same rule. | open |
| Q6 | Livelist entries record a(b) through the stored block pointer (S16 3.2). Remapped blocks (device removal) produce a free entry for the old form and an alloc entry for the new form; the exact rules are left to S30. | open (S30) |
| Q7 | §5.9.4 charges `$FREE` with L's header but subtracts C's whole uncompressed value from C; when embedded blocks exist, `$FREE` uncompressed and C's ancestors' uncompressed totals therefore drift relative to each other until processing ends. Confirm this on a golden pool and whether checkers must tolerate it. | open |
| Q8 | Promotion, rollback and receive exchange whole deadlist objects between datasets and adjust unique values; specify them with S18's later revision. | partly answered: rollback in S18 §6.14 (revision 4); promotion open (S18 Q9), receive open (S24) |

## 9. Revision history

| Revision | Date | Change |
|---:|---|---|
| 1 | 2026-12-01 | initial draft |
| 2 | 2026-12-01 | cross-references to S18 revision 4 (§1, §5.5, §5.6 steps 4 and 10); §5.10.2: processing runs in pass 1 after the administrative changes, so it can start in the queueing txg; Q8 partly answered |
