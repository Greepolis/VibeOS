# NTFS and exFAT, and the limit that made NTFS useless (I5)

Both drivers had been in the tree for months. Neither had parsed a byte. A boot
now carries six mounts and five filesystem implementations:

```
[IO] FSIMAGE name=ext2    sectors=0x1000 got=0x1000 result=OK
[IO] FSIMAGE name=iso9660 sectors=0x2f0  got=0x1000 result=OK
[IO] FSIMAGE name=ntfs    sectors=0x8000 got=0x1000 result=OK
[IO] FSIMAGE name=exfat   sectors=0x8000 got=0x0    result=OK (no marker)
[IO] MOUNTED at=/ type=fat   /vol1 fat   /ext2 ext2
[IO] MOUNTED at=/iso iso9660 /ntfs ntfs  /exfat exfat
```

## NTFS could not read the root of any real volume

`ntfs_index_scan` refused any directory whose entries lived in an
`$INDEX_ALLOCATION` rather than in the resident index root. That reads like a
limitation on large directories, and it is not: **mkntfs gives the root
directory one**, because a fresh volume already contains sixteen metadata
files. So the driver failed at the first lookup on every volume ever produced
by anything other than this project.

The host test could not see it. Its image was synthetic, with a directory small
enough to be resident — the one shape the driver could handle. Fifth time this
phase has found code that worked only in the arrangement it was written
against, with the arrangement doing the work.

The allocation is now walked: the run list is mapped VCN by VCN, each INDX
block is read, its fixups undone, and its entries scanned with the same walker
the resident root uses. Linearly, not as the B-tree it is — every entry appears
in exactly one node, so a scan is correct, and descending would need the
collation rules to make a bounded walk slightly faster.

Sabotage-confirmed both ways, and the pair is the interesting part:

- Skipping the allocation walk turns the **boot** red and leaves the **host
  tests green**. Only the mkntfs image can see it.
- Restoring the old offsets in the extracted walker turns `test_ntfs_list`
  red. That was a mistake actually made while pulling the walker out so the
  root and an INDX block could share it, and the synthetic fixture caught it on
  the first run — which is what that fixture is for.

## exFAT mounts, and does not read a file, and says so

`mkfs.exfat` produces the image; exfatprogs ships no tool that writes into one
without mounting it, and mounting needs root and FUSE — which neither a
developer machine nor a CI container reliably has. NTFS is luckier: `ntfscp`
writes into an image directly, so its marker is staged with no privileges and
no host driver touching the artefact.

So the exFAT row carries no marker and the boot reports `OK (no marker)`.
Mounting a real `mkfs.exfat` volume and reading its root is far more than that
driver had ever done; folding it into plain `OK` would claim a byte comparison
that did not happen, and a gap that is visible is worth more than one that is
not.

## Two smaller things this turned up

**A silent refusal that named the wrong cause.** `LOOP_MAX` was 2. The third
and fourth images were refused, and every refusal in `vibeos_x86_64_loop_attach`
was a bare `-1`, so the caller reported the likeliest one: *no image on this
medium*. For a boot that sentence was simply false — the images were on the
disk. Every refusal now says which it was, and the gate tolerates only a
genuine absence.

**A field written on one path and read on all of them.** The reported byte
count was a single global, and the exFAT row — which never reads a file —
printed the previous row's value. Cleared by the function that owns the
contract now, which is the rule this project already wrote down after
`interp_base`.

## The wedge measurement, and what it actually found

Adding these two images raised the wedge rate: 2 wedges in 12 boots with four
images against 0 in 12 with two, same binary, only the medium differing. The
obvious explanation — more synchronous work during bring-up — does not hold:
bring-up costs about 0.8 s more, and the wedges happen 45 s later.

Catching one said why it is not about filesystems at all:

```
[HW][TRAP] cpu=3 vector=0xd rip=0xdead0000dead0000 rsp=0x22d5d10 -> PANIC
[MM] POISON_BROKEN frame=0x22d5000 word=0x1a0 found=0x22d5d10 owners=0
```

A core executed the free-page poison pattern, and the frame the poison detector
names is `0x22d5000` — which is the **CR3 of another core in the same wedge
report**. A task running on an address space whose top-level page has been
freed. That is the silent-wedge family this project has documented, caught this
time by the poison and the guard rather than going quiet.

`freed_by` symbolises to `vibeos_isr_stub_table`, which is not a plausible
caller, so that field is not to be trusted as it stands — first question when a
detector fires is whether the detector is right, and part of this one is not.

These filesystems did not cause that. They changed the timing and the
allocation pattern enough to make it more likely, which is the only role they
play in it. It is recorded here rather than in a filesystem commit because it
belongs to the memory manager, and it is open.

## H-011: an attribute length that wrapped the record open (fixed 2026-09-11)

`ntfs_find_attr` bounded an attribute with `off + attr_len > size` and
`ntfs_data_attr` with `at + attr_len > size`, both in `uint32_t`. An attribute
length from the volume wraps that sum: `0xFFFFFFF0` at offset 64 adds up to 48
and passes. The resident-value checks after it are correct only if `attr_len`
is, so a value longer than the whole record was accepted.

What made that worse than a wrong read: the MFT record is a local array on the
kernel stack in lookup, in `read_at` and in one more function, and `read_at`
copies the resident value to its caller. The bytes after the array - whatever
the kernel stack held - went to user space.

Every bound in both functions is now `length > size - offset`, once `offset <=
size` is known. That is the rule for any length read from a volume: the sum
wraps, the difference cannot once the offset is inside.

`test_ntfs_attr_length_wrap` edits record 9 of the host test image - a resident
`$DATA` holding "inner" - to that length and a 4096-byte value, remounts, and
looks the file up. Refusing it is a correct answer; if it is found, neither its
size nor a read may exceed the record. Red on the old code, green on the new.
It does not depend on what the stack happens to contain.

The finding asked for the same sweep through every filesystem parser, and it
was done. Record walks with 8- or 16-bit lengths over small offsets - ext2
directory entries, ISO9660 records, NTFS index entries and run headers - cannot
wrap 32 bits. The four `read_at` paths (exFAT, ext2, ISO9660, NTFS) use
`offset + len > node->size` after establishing `offset < size`: that wraps
only with a size declared within 4 GiB of 2^64 and an offset in that range,
and then `len` is not trimmed. Much harder to reach, still wrong, and recorded
in the review tracker to be fixed with M-009 and M-010.

Host tests green. `check.sh all` was **red once**: one of its three boots failed, and
its log was overwritten by the next boot, because the check loop kept no
evidence - so that failure could not be read. The loop keeps failed logs now.
Twelve boots on the same kernel, every failure kept: 12 pass, 0 fail.

## M-009, M-010 and the read-path audit: arithmetic from a volume (fixed 2026-09-11)

Three defects of one kind - a number read from the volume used in arithmetic
that wraps or is undefined before anything checks it.

**M-009, exFAT.** A contiguous file's cluster was `first + index` in 32 bits,
with `first` taken from the stream entry unchecked: `0xFFFFFFFE + 4` is 2, a
cluster the volume has, and `exfat_read_cluster` only ever saw the wrapped
value. `exfat_nth_cluster` now checks the first cluster against the volume and
the index against the clusters left after it, before the sum. Found beside it:
`read_at` truncated the cluster index to 32 bits, so a declared size past 2^32
clusters read the file's own start again; the index is computed in 64 bits and
refused past 2^32.

**M-010, NTFS.** `ntfs_next_run` took each field size from a header nibble -
up to 15 bytes - and shifted byte `i` by `8 * i` into a 64-bit value, past the
width of the type from the ninth byte. Sizes above 8 are refused. More than was
reported: the sign extension `-((int64_t)1 << (8 * off_size))` was already
undefined at the largest legal size, and shifting a byte into the sign bit of
an `int64_t` is undefined too; the offset is assembled and extended in unsigned
arithmetic now, and the running start is summed unsigned as well, since a
signed sum of volume-supplied deltas can overflow. The review's second
candidate, `vcn < seen + run.length` in `ntfs_map_vcn`, is `vcn - seen <
length` now, with the running total refused before it could wrap.

**The read-path row from the H-011 audit.** exFAT, ext2, ISO9660 and NTFS
`read_at` trimmed with `offset + len > size` after `offset < size`; for a size
declared near 2^64 the sum wraps and the length is not trimmed. All four use
`len > size - offset`.

`test_exfat_cluster_arithmetic_bounds` reads a forged node three ways - a first
cluster that wraps onto cluster 2, an index past 2^32 clusters, and an offset
whose sum with the length wraps - and each must return nothing.
`test_ntfs_run_header_sizes` lengthens BIG.BIN's run attribute and gives its
first run a nine-byte length field; it must not decode. Both were red on the old
code and are green. Two limits on what that red proves: the exFAT test stops at
its first failing case, so the three cases were not each shown to fail on their
own; and the NTFS defect is undefined behaviour, so its red shows what this
compiler made of it, not what any compiler would. Before either ran, two test
bugs were caught in review: the exFAT test would have overwritten the root
directory it then read, and the NTFS test fitted twelve run bytes into an
attribute holding eight, so the old "do the bytes fit" check would have refused
the header and the test would have passed on the defect.

Host tests green, `check.sh all` green (three boots; the boot volume is FAT and
these drivers are not on its path).

## M-246, M-248, M-249: volumes as they come (2026-12-24)

Both drivers refused any cluster over 4 KiB, which is what an SDXC card and a
large Windows volume have. The limit was a buffer on the kernel's stack; a file
is read straight into the caller's buffer now, and a directory in 2 KiB pieces.

NTFS assumed more than it checked. The master file table was taken to be in
one piece, so on a volume where it is not, a record past the first piece was
whatever lay there. It is read through its own run list now, made into a map
at mount. A record must be in use, say its own number, and be on the sequence
number the directory's reference carries. A file whose extents outgrew its
record keeps them in others, named by `$ATTRIBUTE_LIST`; that is followed.
Compressed and encrypted files were returned as their raw clusters and are
refused (EOPNOTSUPP); bytes past the initialised size read as zeros.

The buffers for all this are the volume's, not the stack's: the driver was
already serialised, for its index block.

Checked against volumes this project did not write: `mkntfs` at 512 B, 4 KiB
and 64 KiB clusters with 120 files put in by `ntfscp`, each read back and
compared, and `mkfs.exfat` at 4, 32 and 128 KiB. A table in pieces and an
attribute list are proved by the host fixture only.

The rest of M-249 on 2026-12-25. A name is matched by Windows' own case table,
the one the NT personality has and Windows writes to a volume's `$UpCase`, so
`É` finds `é`; the volume's copy is not read. And a directory's index blocks
are asked of its `$BITMAP` first: one Windows has freed keeps its entries, and
files deleted since were listed from it.

2026-12-27. A name in a large NTFS directory is looked up down its B+ tree
instead of in every index block (#114): eighteen sectors for a name that is not
there among 1,512 on a volume mkntfs made. Where the tree cannot be believed -
an order that rests on a character outside ASCII, a block that is not the one
its parent named - every block is read as before (`fs-ntfs-tree.txt`).

And both drivers list by position (#88): a listing goes on from the byte it
stopped at, where each entry used to be counted from the directory's start
(`fs-ntfs-list-from.txt`, `fs-exfat-list-from.txt`). exFAT still follows the
directory's chain to that byte, a table entry for each cluster.
