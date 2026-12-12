# Checkpoint Recovery

## Commit point

A checkpoint commits when the main WAL's `CHECKPOINT` record is durable. Before that record exists,
recovery discards the shadow files written for it and replays the WAL. After it exists, recovery
applies the shadow files of the main database, every graph created with `CREATE GRAPH`, and every
partition child, then retires the WALs and removes the shadows. A crash at any point either repeats
the shadow apply or finds nothing left to do.

The checkpointer keeps that ordering:

1. Flush the main, graph, and partition shadow files and sync their shared parent directory.
2. Write and sync the main `CHECKPOINT` record.
3. Apply the shadow pages to the data files.
4. Retire the graph WALs, then the main WAL: truncate, sync, unlink, and sync the parent directory.
   A pinned checkpoint keeps the main WAL (see Pinned checkpoints).
5. Remove the shadow files.

Recovery repairs a file before parsing anything from it. The main file's shadow pages are
replayed before its catalog and metadata are read, and partition children follow the same rule:
recovery registers each child's file, replays its committed shadow pages, and only then reads the
child's database header, page manager, and table metadata. A power loss during step 3 can leave a
child's new header page durable while the page-manager pages it references are still torn; parsing
the file before the replay would read garbage and make the committed checkpoint unrecoverable.

The parent-directory syncs make renames and removals durable against power loss only where the
filesystem supports directory syncing: not on Windows, not where the OS reports it unsupported
(the error is accepted silently), and not on extension filesystems that do not implement
directory sync. There the ordering still recovers from a process crash — file operations already
reached the OS — but power-loss durability of those directory entries is not guaranteed.

If a step fails after the commit point, the database refuses further writes until it is reopened,
and recovery finishes the checkpoint. A failure before it rolls the checkpoint back; if that rollback
fails too, the database refuses further writes the same way.

A checkpoint that runs automatically after a commit never fails that commit, which is already in
the WAL: its failure is printed as a warning, and a later commit tries again, or fails if the
failure made the database refuse writes. The checkpoint that `COPY` or a large `CREATE INDEX`
requires is different, since their data is not in the WAL: its failure fails the statement. If the
checkpoint was rolled back, the changes are lost on restart unless a later `CHECKPOINT` succeeds;
if it made the database refuse writes, they survive the restart only if the checkpoint's record
reached storage.

When an automatic checkpoint is due and another writer is active or entering, the committing
thread normally returns immediately. On a subsequent eligible commit, it closes the write gate
and waits for active writers if the first deferral was at least 30 seconds ago. WAL growth can
trigger the same wait sooner, including on the first eligible commit. The initial size limit is
`checkpoint_threshold` plus the larger of `checkpoint_threshold` and 1 MiB, or 32 MiB with
the default settings. After a timeout or a checkpoint that retains the WAL for a reader, the next
size-triggered wait allows another `max(checkpoint_threshold, 1 MiB)` bytes of growth.

The first deferral is logged to standard error. A fallback logs the number of deferrals, elapsed
time and active WAL size. If the writers drain sooner, the next successful checkpoint logs how
many times it was deferred. A drain timeout leaves the commit durable and allows later commits
to retry.

## Pinned checkpoints

A checkpoint taken while a read-only transaction is open keeps the WAL that transaction may still
need: it does not rotate the WAL, so its `CHECKPOINT` record stays in the active WAL and later
commits follow it. Its cleanup writes the marker file `<db>.pinned.tmp` before removing any shadow
file, and every `CHECKPOINT` record logged into the active WAL first removes the marker. The marker
therefore means that every `CHECKPOINT` record in the active WAL has been applied.

A transaction committed after a `CHECKPOINT` record proves that checkpoint completed, since the
write gate is held until a checkpoint's cleanup ends and a failure after its record poisons the WAL.
Recovery then replays only the records after the last `CHECKPOINT` and removes a remaining shadow
file, which belongs to a later checkpoint that never logged its record. The `CHECKPOINT` records
stay in the WAL, so when such a transaction is the only proof, recovery writes the pinned-checkpoint
marker before it removes the shadow. A `COMMIT` after a `CHECKPOINT` without its `BEGIN`, which the
engine never writes, leaves the earlier rule in place: with a shadow file, only the records before
the first `CHECKPOINT` replay. Records that end in no `COMMIT`, such as a torn commit, are a torn
tail of the last `CHECKPOINT`, and the WAL counts as ending in that record.

Recovering a WAL that ends in a `CHECKPOINT` record writes: it applies or removes the shadow files
and retires the WAL. A read-only open therefore refuses such a database with `Cannot open database
in read-only mode while checkpoint recovery is pending`, also when the `CHECKPOINT` is followed by
a torn commit; opening it read-write once recovers it.

When nothing was committed after the last `CHECKPOINT` record, the marker decides. With it,
recovery discards the shadow files of the main database and partition children, and those of named
graphs as described below.
Without it, a remaining shadow is replayed as the committed checkpoint's, and a missing one is an
error. A marker written by an older build holds `1` instead of `2` and only proves that a missing
shadow was applied. A marker that is not exactly one of these bytes, such as the empty file a crash
while writing it can leave, counts as no marker.

A pinned checkpoint retires every checkpointed (loaded) named graph's WAL anyway; standalone
sessions must not be open concurrently with the checkpoint. A named graph's commits go to the main
WAL; its own WAL holds only the records of a session that opened the graph's file on its own, which
the checkpoint has applied. A graph WAL found at recovery is therefore newer and is replayed.
Older builds kept those graph WALs. Under an older build's marker, graphs therefore load this way
only when no named graph has a non-empty WAL of its own (either the active or the frozen WAL);
otherwise they recover through their own shadow files, which refuses to open once those are gone.
A graph WAL alongside a shadow under such a marker is treated as applied and retired without
replaying, so a standalone write made after that checkpoint would be dropped in that window;
upgrading and checkpointing again clears the window. When transactions follow the last `CHECKPOINT`,
a graph WAL replays regardless of the marker, as in older builds.

A checkpoint also keeps the storage that an open transaction may still scan. A dropped table, index
or partition is freed by the first checkpoint at which every open transaction began after the
snapshot of the first checkpoint that saw it dropped; an index dropped before its table goes with
the table. Such a transaction sees the drop and does not scan the dropped storage: a prepared
statement compares its plan's catalog version again inside the transaction it runs in, and rebinds
if DDL changed it. That version is the main catalog's, so the check does not cover DDL inside a
named graph. A long transaction thus holds back everything dropped while it is open. Until a
dropped table or index is freed, it stays in memory, and each checkpoint writes its pages to the
free list on disk as retained ranges, which the running process never reuses, so a crash leaves
them free. A dropped partition keeps its file until then. A crash before that leaves the file on
disk, and a partition or named graph created later under the same name reuses the file, keeping
its old pages allocated. Constraint indexes are freed at the next checkpoint whatever the open transactions: only
write transactions use them, and none runs during a checkpoint.

## Failed commits

A transaction whose changes cannot be applied after its `COMMIT` record is durable, for example
because the buffer pool is full, is rolled back in memory and gets an `ABORT` record naming the WAL
offset where its records start. Recovery skips the transactions such records name, so a `COMMIT`
that reported an error is not applied once its `ABORT` is durable. If the `ABORT` record cannot be
written either, the database refuses further writes until it is reopened, and recovery then
applies the transaction. The `ABORT` always lands in the WAL file of its `COMMIT` with no
`CHECKPOINT` record between them, since a checkpoint waits for the failed transaction's rollback;
recovery ignores an `ABORT` that names no transaction committed in its file after the last
`CHECKPOINT` before it.

## Torn WAL tails

With `throwOnWalReplayFailure` false, recovery drops a torn tail of the WAL and keeps the commits
before it. A torn tail is what a crash or a power loss can leave in data written after the last
sync:

- a record whose frame runs past the end of the file;
- a complete record that fails its checksum with no intact record after it, as when the unsynced
  end is zero-filled or stale;
- a complete record that fails its checksum and overlaps an aligned, all-zero 4 KiB block, a hole
  the file system can leave in the unsynced end while later frames survive.

A checkpoint starts only after every earlier commit was synced, so damage before an intact
`CHECKPOINT` record is not a torn tail. Any other failure refuses the open and leaves the WAL
untouched: a damaged record or header with an intact record after it, or a record that matches its
checksum but cannot be replayed, such as one of a type a newer version wrote. The error gives the
size to truncate the WAL to, which opens the database without the transactions from that point on.
When a `CHECKPOINT` record follows, truncating would replay transactions the checkpoint already
applied, so the error says not to truncate. Truncating also drops any `ABORT` record from that
point on, so a transaction it cancelled before that point is applied.

The rule is a heuristic. Without checksums a record that does not decode counts as damaged. The
next record is found through the length fields, so a damaged length field hides the records after
it, and they are dropped with the tail, even when a `CHECKPOINT` record is among them; recovery
then replays transactions the checkpoint already applied. A damaged `CHECKPOINT` record is not
recognized either: if the open is refused and no intact `CHECKPOINT` record follows it, the error
advises truncating the WAL at it, and recovering from the truncated WAL replays the transactions
that checkpoint already applied. A damaged record whose data holds an aligned 4 KiB block of zeros
counts as a hole, so the records after it are dropped too. A power loss that leaves other damage
before intact records, such as stale data or a hole smaller than 4 KiB, refuses the open. A failed
read or allocation, including a full buffer pool, is not damage: the open fails with that error and
the WAL is kept. With `throwOnWalReplayFailure` true, every failure refuses the open.

## Checkpoint bundle format

`CheckpointRecord::bundleFormatVersion` is 2 for checkpoints written by current builds, including
nightly builds made from them. Version 1 records come from the first builds of this recovery
format, and version 0 records come from older builds, including 0.21.2 and every earlier release,
and have no version field. Recovery rejects an unsupported checkpoint version before applying that
checkpoint's shadow pages; opening a database may already have recovered other graphs before it
encounters the unsupported version.

Version 1 and version 2 share the bundle layout. A checkpoint of either version stamps every
shadow file header with `ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID` instead of a real database ID,
and recovery identifies the data file through the last database-header page in the shadow, which
must match the data file's database ID before any page is written.

Version 2 changes the WAL record encoding. Every record a version 2 build writes ends with an
`ownerCatalogName` trailer naming the graph catalog the record replays against; the trailer is
empty for main-database records, and its absence in a version 1 record is detected from the
record's framed length. A sequence update that names its sequence is written as the distinct
`UPDATE_SEQUENCE_NAMED` record type — the name lets replay find the sequence by name, because an
implicit serial sequence has no create record, so its entry ID can shift between logging and
replay — while a version 1 build writes only the plain `UPDATE_SEQUENCE` record. Recovery decodes
both versions' records. An older build cannot: it reads a record type it does not know as an
invalid record type, and a record type it does know decodes with the trailer skipped and replays
against the main catalog, so a WAL written by a version 2 build must be replayed and checkpointed
by a version 2 build before an older build opens the database (see Downgrades).

A graph data file opened on its own (outside the database it was created in) checkpoints through
the same format: its WAL ends in a version 2 `CHECKPOINT` record and its shadow carries the
sentinel. Reopening the parent database recovers such a graph from that record — including a
checkpoint interrupted after the record became durable — after validating the graph's WAL header
against the graph data file and requiring the sentinel in its shadow header.

Every bundle also records the database ID of the database that is writing it. When the parent
database checkpoints, its graphs' shadows are stamped with the parent's ID, so a graph opened on
its own can tell that a pending bundle belongs to the parent: the bundle's fate is decided by the
parent's WAL, which the standalone open cannot see. Such an open refuses with an error rather
than replaying or discarding the bundle, and leaves the shadow and WAL files untouched. Reopen
the database that owns the bundle so its recovery finishes the checkpoint, then open the graph on
its own again.

Recovery reads the checksum flag of an attached-graph WAL from the WAL's own header, so a graph
opened on its own may be opened with either checksum setting: its committed changes are replayed
or its committed checkpoint recovered when the parent database is reopened. The database's own
WAL must instead match the configured setting. A mismatch is a configuration error, not a torn
tail, so it fails the open even with `throwOnWalReplayFailure` false and leaves the WAL untouched.
An all-zero header, which a power loss before the WAL's first write reaches disk can leave, was
never written and counts as a torn WAL instead.

## Downgrades

Before opening a database that a version 2 build has written with an older build, run `CHECKPOINT`
on a version 2 build and let it succeed. The checkpoint is the step that empties the WAL; a clean
close does not, because `force_checkpoint_on_close=false` leaves version 2 records in the WAL tail
and an auto-checkpoint fires only once the WAL grows past `checkpoint_threshold`.

A pending version 2 checkpoint means `<db>.wal` or `<db>.wal.checkpoint` ends in a `CHECKPOINT`
record and `<db>.shadow` exists. Older builds refuse such a database because the shadow header does
not match the data file. Their error message suggests deleting the shadow file. **Do not delete it.**
After the commit point, the shadow files hold the only copy of the committed pages, and deleting them
loses committed data. Reopen the database with a build that writes version 2, let recovery finish,
and checkpoint before going back to an older build.

An ordinary version 2 WAL tail — owner trailers on the records but no pending checkpoint — is the
quieter hazard: an older build does not reliably refuse it. A record type the older build knows
decodes with the trailer skipped as unknown trailing bytes and replays against the main catalog,
silently misapplying records meant for a graph. A record type the older build does not know, such
as `UPDATE_SEQUENCE_NAMED` or `ABORT`, is no safer: with the default non-throwing replay
configuration the decoding error is treated like a corrupt WAL tail — the older build replays the
committed prefix and truncates the WAL there, silently discarding that transaction and every
transaction recorded after it. For `ABORT`, which marks a transaction that failed after its
`COMMIT` record was written, the older build also applies the transaction it undoes. Setting
`throwOnWalReplayFailure` to true rejects an unknown record before that WAL
is applied, but it still does not make downgrading safe: a WAL containing only recognized
record types passes validation, and its owner trailers are ignored. This is why the successful
`CHECKPOINT`, not a clean close, is the downgrade gate.

A database with neither a pending checkpoint nor any remaining version 2 records has the same
on-disk format as before and opens with older builds.

## Version 0 checkpoints

Older builds stamped the WAL and shadow headers with whichever graph was selected when the file was
written, so these IDs can differ from the file's own database ID. Recovery accepts such headers
only for version 0 records, and then requires the shadow's last database-header page to match the
data file it is applied to.

Older builds also committed each graph's checkpoint separately, with a `CHECKPOINT` record in the
graph's own WAL, after the main checkpoint had finished. Recovery applies a graph shadow when the
graph's WAL ends in such a record, even if the main WAL has none. It refuses to open the database
if that graph shadow is missing, because the graph pages may not have been applied. A graph shadow
without a graph `CHECKPOINT` record was never committed, and recovery discards it.
