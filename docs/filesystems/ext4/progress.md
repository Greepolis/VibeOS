# ext4

The native root's format, decided 2026-11-03; the plan and its five steps are
[filesystems/ext4/design.md](design.md). The driver is
`kernel/fs/ext2.c`, which reads ext2 and ext4 through one set of operations and
registers under both names: a volume with extents or 64-bit numbers is
mounted as `ext4`, any other as `ext2`. Since step 2 `kernel/fs/ext4_write.c`
writes an `ext4` volume it can keep true (the table below the step), and
`kernel/fs/ext2_internal.h` is what the two files share.

## Step 1: read ext4 - done 2026-11-03

- **What it reads**: extent trees at any depth up to ext4's own five levels,
  uninitialised extents as zeros, 64-bit group descriptors and block numbers,
  flex_bg, whole 256-byte inodes, and htree directories read as linear ones -
  which they are designed to be.
- **Checksums** (`metadata_csum`, crc32c with ext4's seed): the superblock,
  every group descriptor, every inode (both halves), every extent index or
  leaf block and every directory leaf block are checked on read. A mismatch is
  refused, counted (`vibeos_ext2_csum_failures`) and reported to the
  must-be-zero registry; nothing it covers is used.
- **Features**: the incompat word is checked against what the driver reads; a
  volume with any other bit is refused and the bits are kept for the caller
  (`vibeos_ext2_last_refused_features`). A volume whose journal needs replay
  (`RECOVER`) was refused; step 3 replays it.
- **The oracle**: `scripts/dev/verify-ext4.sh`, run by `check.sh`. The host
  builds a tree (`scripts/dev/ext4-tree.py`), `mkfs.ext4 -d` puts it on a
  320 MiB volume with three groups, `e2fsck -D` indexes the large directory,
  `e2fsck -fn` must find it clean, and `vibeos_ext4_exercise` reads every file
  through the driver - in pieces that start and end inside blocks - and lists
  the tree with each file's crc32, held line by line against the host's
  listing of the tree itself. The script also checks the fixture did its job:
  the sparse file's extent tree has an index level, and the directory is htree.
  Then two damaged copies, made with debugfs: an inode whose checksum is zeroed
  must not be read, and a volume claiming `inline_data` must not mount and must
  name bit 0x8000.
- **At boot**: `EXT4.IMG`, made by `mkfs.ext4` with its defaults, is mounted
  at `/ext4` and its marker file read back; the gate asserts it beside ext2's.
- **Sabotage**: `scripts/dev/cases/ext4-read.txt`, seven cases, all red - an
  index node that always descends into its first child, a block read at its
  extent's start, an inode checksum not checked, an inode checksum over 128
  bytes only, an unknown feature mounted, group descriptors read at 32 bytes,
  and the wrong checksum seed.

## Step 2: write ext4, without the journal - done 2026-11-05

- **What is written**: a volume mounted as `ext4` with extents, filetype and
  `metadata_csum`, on a device that takes writes, and with no ro_compat or
  compat feature the writer does not keep (`ext4_w_mount`); 256-byte inodes,
  4 KiB blocks or less. Anything else, and the boot's `EXT4.IMG` (whose loop
  device has no write at all now - `hw_fsimage_write` is gone, the field is
  NULL, which is what blockdev.h calls a read-only device), gets the reading
  operations only. ext2 stays read-only.
- **The operations**: `write_at`, `truncate`, `create`, `mkdir`, `unlink`,
  `rmdir`, `rename` (with NOREPLACE, a directory over an empty one, ".." and
  link counts across parents, refusing to move a directory below itself),
  `link`, `symlink` and `readlink` (under 60 bytes in i_block, longer in a
  block), `setattr` and `setattr_node` (mode, owners with the high halves,
  atime, mtime), `getattr`, `statfs`, `sync` (a flush of the cache) and
  `write_file`. Times come from `vibeos_fs_now_ns`, with the nanosecond words.
  The table is `.serialize = 1`: the VFS holds the mount's lock, so the driver
  has none, and the reader's inode cache is dropped on every inode written.
- **What is kept exact** (all of it checked by `e2fsck -fn`, which does not
  check the superblock's totals, so the script sums the groups' own): the
  superblock's free block (64-bit) and inode counts and its checksum; each
  group's free blocks, free inodes, directories, unused inode tail, flags, both
  bitmap checksums (lo and hi) and its descriptor checksum; each inode's
  checksum (both halves) and `i_blocks` (data, tree blocks, attribute block);
  extent leaf checksums; directory block tails. A group `mkfs` left
  `BLOCK_UNINIT` or `INODE_UNINIT` is initialised on first use: the block
  bitmap is built from the superblock copy and descriptors the group carries
  (sparse_super), the reserved descriptor blocks, whatever of any group's
  bitmaps and inode table lies inside it, and the padding past the last block;
  the inode bitmap is zero with its padding set.
- **Extents**: a file's tree is read into a list in the volume's state
  (`fs->ext`, 1360 entries - four leaves of 340 - which is the most a depth-1
  tree under the inode's four index entries can hold, so the cap costs
  nothing the format could do at this depth), changed there, and written back:
  in the inode up to four extents, else as leaf blocks under index entries.
  New leaves are written before the inode names them and the old ones freed
  after. Adjacent runs merge (an allocation asks for the block after the
  file's last); a write into an unwritten extent splits it around the block
  and makes only that block written; a tree that would pass 1360 extents is
  `EFBIG`, and one Linux made deeper than depth 1 is read and not rewritten.
- **Directories**: a record goes into slack - an emptied record or the tail of
  a live one - or into a block added to the directory; a removal merges into
  the previous record (or empties the first of a block); every block keeps its
  12-byte checksum tail. The first change to an htree directory turns it into
  the linear directory every reader accepts: the root block becomes a leaf, each
  interior index block an empty leaf, and the index flag goes (`e2fsck -D`
  rebuilds an index when someone wants one). `dir_nlink`: a directory's count
  stops at 65000 and says 1.
- **Per-volume state**: `VIBEOS_FS_STATE_BYTES` 4608 -> 32768. `vibeos_ext2_t`
  is 29,992 bytes now (the superblock as on the volume, two 4 KiB buffers - the
  operation's and the allocator's - and the extent list); no allocator, no
  static buffer shared by two volumes, and two volumes are written at once.
  The cost is static: 14 states (8 in `vibeos_storage_t`, 6 in the loop-device
  image table) go from 64.5 KB to 458.8 KB, **+394,240 bytes of .bss**. The
  kernel stack is 4 pages and nothing here puts a block on it; the deepest
  nest is the reader's own (`ext2_dir_find` into `ext2_map_extent`, 4 KiB each,
  under a rename's 1.2 KB frame) - about 10 KB, and the reader's descriptor and
  inode reads now take a sector instead of a block (`ext2_read_part`) to give
  some of it back.
- **E4-001 closed**: `ext2_inode_is_fast_symlink` (Linux's rule - no blocks of
  its own, attribute block excepted, and no extents flag) makes `read_at` serve
  a short link from i_block. **E4-003 closed**: the fixture has an extent
  `debugfs fallocate` made, the blocks under it are junk, and it reads as zeros;
  the writer's split of one is held against a host file.
- **The oracle** (`scripts/dev/verify-ext4.sh`, run by `check.sh`; everything
  below is judged by tools that are not ours - `e2fsck`, `debugfs`, `dumpe2fs`,
  and the host's own file calls):
  - a 768 MiB volume of six groups, `mkfs.ext4 -d` from the host tree (which now
    has the unwritten extent, a file of 400 extents - two leaves under an index -
    and the 40-extent file), `e2fsck -D` for an htree directory; groups 1, 3 and
    4 are the `BLOCK_UNINIT` ones mkfs leaves (the script requires exactly
    those, and fills their on-disk bitmaps with ones so that reading one
    shows); the free space of the first two groups and the blocks under the
    unwritten extent are filled with 0xA5, because a volume that is zero
    wherever nobody wrote forgives every missing memset;
  - the exerciser's `apply` mode runs a script (`ext4-tree.py script`, 96
    steps) through the VFS wrappers: creates, appends, writes past the end and
    into holes, overwrites with unaligned ends, truncates down (into a block)
    and up, an unwritten extent written into, trees that change depth both ways
    (40, 400 and 600 extents), directories made four deep and removed, a
    directory renamed in place and to another parent, a file over a file, a
    directory over an empty one, refusals (EEXIST, ENOTEMPTY, EINVAL below
    itself, ENOTDIR, ENAMETOOLONG, EPERM for a directory link), hard links,
    symlinks of 12, 111 and 1999 bytes, a 255-byte name, the htree directory
    changed three ways, 300 files into one directory (more than a block holds,
    inodes spilling into the next group) and two of them unlinked and the hole
    reused, `chmod`/`chown` (owners past 16 bits)/`utimes`, `write_file` over
    itself, and 200 MiB written, overwritten in the middle, cut to 120 MiB and
    written again - which leaves the first group and takes blocks from the
    `BLOCK_UNINIT` ones;
  - then `e2fsck -fn` must be clean; the superblock's free counts must be the
    groups' sum; `/big.bin` must be at most six extents (merging is not a
    format rule, so e2fsck cannot ask for it); `debugfs rdump` reads the whole
    volume out and `ext4-tree.py compare` holds it against the host's copy,
    to which the same steps were made by `os.*`: names, types, sizes,
    contents, modes, link targets, explicit mtimes, and owners (`debugfs stat`,
    the host user cannot chown); and the driver's own reading of what it wrote
    (the reading operations on the volume as `walk`) must list the same tree;
  - a fresh 320 MiB volume whose second group is `INODE_UNINIT` gets 460 files
    and must end clean with that flag cleared; a 24 MiB volume is written until
    the driver says `ENOSPC` (exactly that, the file keeps what was written),
    must be clean, and after a truncate must take a new file.
- **Sabotage**: `scripts/dev/cases/ext4-write.txt`, 33 cases, all red -
  bitmap checksums (block, inode), group free blocks (allocation, free), free
  inodes, directory count, the unused-inode tail, the superblock's free blocks
  and inodes, superblock and descriptor checksums, the inode checksum's high
  half, the leaf checksum, extent merging, the split into leaves, `i_blocks`,
  the directory tail, the htree flag, removal merging, a new directory's
  parent link count and ".." and a moved directory's, a last-link unlink,
  NOREPLACE, a `BLOCK_UNINIT` group read from disk, built without the
  superblock copy, left flagged, an `INODE_UNINIT` group left flagged and its
  padding, a write into an unwritten extent, the zeroing of a new block's
  uncovered part and of a truncated block's tail, and a directory that does
  not grow. Two were NOT RED on the first run - both superblock totals, which
  e2fsck does not hold the superblock to - and the script now sums the groups'.
  One HUNG: a directory whose ".." names itself sent `rename`'s walk to the
  root round in a circle; the walk is bounded now (and EIO). `ext4-read.txt`
  gains the two reader cases for E4-001 and E4-003 and lost its stale anchor.
  One earlier reader case ("an index node always descends into its first
  child") had stopped being red when the fixture changed; the 400-extent file
  made it red again.
- **Gate**: `check.sh all` rc=0, warnings=0, clang-warnings=0, the static checks
  ok, host tests pass, `ext4=ok entries=621 written=936`, the kernel without the
  NT personality clean, boot `cli_and_network_verified` with `/ext4` mounted
  through the reading operations. Six boots, two at a time: 6/6 clean. Six
  boots three at a time (`boots.sh`'s default) measured 3/6 and the three
  failures were one signature - `guest_still_talking` at the 300 s budget in
  `busybox_cat`, no fault, no trap, no wedge report - on a host where a boot
  alone reaches `kernel_cli_ready` in 128 s (this change, single boot) against
  148 s for the parent's last recorded one, and where the passing boots of the
  same run reached it at 215-237 s: the host's, not a regression. The failing
  logs were kept, not cleared.
- **Harness note**: `sabotage.py` splits `SABOTAGE_VERIFY` without a shell, so
  the `a && b` form that `ext4-read.txt` documented scored every case red with
  no output. The lines say `bash -c '...'` now.

## Step 5: the intensive test - done 2026-11-09

- **What it does** (`scripts/dev/ext4-torture.py`): for each seed, a random
  sequence of operations - create, write at an offset, writes with holes
  between them, truncate, mkdir, rmdir, unlink, rename and rename without
  replacing, link, symlink, chmod, the whole-file write, a directory filled
  past a block - is run by the host's own kernel on a directory, and whatever
  each call returned, success or an errno, becomes the line the driver must
  match (`fail ERRNO ...`). Names come from a small pool, so calls collide.
  The model is Linux; nothing in this project decides what an operation
  should have done.
- **Judged by**: `e2fsck -fn` on the volume the driver leaves; the superblock's
  free counts against the groups' sum and its checksum, from `dumpe2fs` (e2fsck
  mends both without calling a volume unclean); the tree read back through the
  driver against the host's, line for line. For the seeds with cuts, the
  device stops after a random write: the driver's replay and e2fsck's must each
  be clean, must agree, and the tree must be one the host's passed through.
- **Volume shapes**: the seed picks 1 or 4 KiB blocks, 16, 64 or 128 MiB (one
  group or several, groups mkfs left uninitialised), a journal or none (one
  seed in five: step 2's writer, which keeps the superblock itself), and in one
  seed in three a starting tree with a directory of 300 entries that `e2fsck
  -fD` indexes, so the driver changes an htree directory it did not make.
- **What a cut may leave that is no state**: ordered mode writes data in place
  ahead of the commit, so a write over bytes a file already had, cut before its
  commit, leaves the old tree with some of those bytes new. Linux leaves the
  same. It is accepted in exactly that shape - the state before that write, the
  old size, and every byte, read by `debugfs`, the old one or the new one - and
  counted as `torn_writes`. A punch is such a write too (2026-11-19): it
  zeroes the partial blocks at its edges in place before the commit that frees
  the whole ones, and the generator had recorded only `write`s, so a cut
  inside a punch read as `not_a_state` (nightly seeds 1000017917, 1000017985).
- **Found by the nightly, 2026-11-19**: renaming an indexed directory pointed
  its ".." with a leaf's checksum stamped on the htree root (`dir_dotdot`);
  the next change to the directory made it linear and hid that, so only a cut
  in between showed it - e2fsck, "root node fails checksum" (seed
  1000017949). The first change to an indexed directory now makes it linear
  here too; `ext4-dotdot.txt` puts the old code back and goes red.
- **Found by the nightly, 2026-11-28**: replacing a whole file
  (`write_file`) made one `write_at` call, and a write is short by design -
  past the extent window, or past the 64 runs one call may give back. A file
  whose free space came in many pieces after a long run of sparse writes was
  replaced by its first 114 KiB of 145 (seed 132903). It goes on from where the write stopped now;
  `fs-ext4-write-file-short.txt` puts the single call back and goes red.
- **The oracle's own limits again, 2026-11-30** (nightly seed 1000020335,
  `not_a_state`): a cut left a rename uncommitted and a later write over the
  file's bytes on the disk, as ordered mode allows - the bytes were the
  write's own (`pat(148, 71569)`), under the name before the rename. The
  judge took only the names the file had when it was written; it now takes
  every name the file has had while alive (`names_of`). The driver was right.
  The journal's sabotage cases stay red, the one that writes data in place
  over a logged block among them.
- **The oracle's own limits, 2026-11-20.** A cut that leaves a write over a
  file with several names, one of them unlinked by a commit the cut has not
  reached, shows the written bytes under that name too; the judge took only
  the names the file had when it was written (seed 1000018124), and now also
  takes a name that reads exactly as a written one in the state and in the
  cut alike. And e2fsck 1.47, asked to finish an orphan truncate to zero
  through a two-level extent tree, stops at "Already cleared ... block found
  in orphaned inode" and mends the size up to what it left, where Linux's
  mount empties the file (seed 1000018057); it finishes partial truncates of
  the same tree. The driver's committed state was checked by hand and is
  valid. When e2fsck says that, the log is replayed by e2fsprogs alone
  (`debugfs jr`, refused if it leaves `needs_recovery`), the orphan finished
  by the driver as a mount would, and that must be clean and agree; the run
  prints how often it happened (`orphan_fallback=`).
  And a torn file is held to the size of the state it came from, not to the
  size the first later write found (seed 1000018246, 2026-11-21).
- **Found while writing it**, none a driver defect: `mkdir` and `unlink` answer
  0 or -1 by the VFS contract (the errno is the Linux handler's), so for those
  the script asks only for a refusal (`refuse`); the exerciser's commit check
  counted refused lines, which commit nothing; and a file past the writer's
  four leaves of extents gets a short write and then EFBIG where Linux grows a
  level (E4-008, E4-010), so the generator keeps each file under half the cap.
- **Proved**: the 43 sabotage cases of `ext4-write.txt`,
  `ext4-journal-writer.txt` and `ext4-journal.txt`, verified by
  `verify-ext4-torture.sh` (40 seeds, 10 with 6 cuts): 36 red. Not red, and
  red under the checks written for them: extents not joined and an unwritten
  extent (no correctness a tree can show, and `fallocate` is not in the
  exerciser - `verify-ext4.sh`); the five journal cases whose window is a few
  writes wide (a free not told to the journal, a truncate tail zeroed in place,
  data over a freed block, an ignored revoke, the commit before the log) -
  random cuts land in them rarely, the every-write sweep of step 3 always.
- **Runs**: `check.sh` runs `verify-ext4-torture.sh` (60 seeds, 12 with six
  cuts, about a minute and a half); the nightly's `ext4-torture` job runs 1000
  seeds and 150 with ten cuts, sized from the measured cost (3000 and 400 ran into the job's timeout on the first night), on a range that moves with the run number, and
  uploads a failing seed's volume and script.

### Open after step 5

| ID | What | Status |
|---|---|---|
| E4-026 | Operations the torture does not make: chown, utimes, xattrs, fallocate, and writes past 2 MiB in one call; and none that Linux's VFS decides before the filesystem (rename into its own subtree, across kinds, onto another name of the same inode) - those are the handlers' and are tested there | closed: the torture now makes chown, utimes and a single write of 2-4 MiB (`bigwrite`; `write` hands the driver at most 1 MiB a call). chown is recorded in the generator's owner model rather than done - the host's run is not root. fallocate and xattrs stay out: the driver has neither operation, so there is nothing to torture; the VFS-decided cases remain the handlers' |
| E4-027 | A cut is judged only for the tree, not for modes, owners and times: the listing the two sides compare carries paths, types, sizes, link targets and contents | closed: the listing both sides compare (`walk attrs`) carries every file's and directory's permission bits, owner and group, in the final tree and in every state a cut is judged against; the mtime is compared where utimes set it and nothing wrote since, the only mtimes the host and the exerciser share a clock for. `cases/ext4-attrs.txt` (owner high half, group, utimes, chmod) goes red on 35-56 of 60 seeds each |
| E4-028 | The root's files belonged to the uid that built the image (1000 in WSL) and were 0777 when the build tree was on a Windows disk: `mkfs.ext4 -d` copies both from the host | **closed 2026-11-10**: `make-boot-disk.py` gives every inode to root with `debugfs`, and `make-root-tree.py` sets the modes - directories 0755, `/tmp` and `/var/tmp` 1777, `/root` 0700, programs and libraries 0755, the rest 0644 |
| E4-031 | The torture's generator is not wholly deterministic: 60 seeds have twice given 26135 operations where they usually give 26140, with no change to the generator - something of the host's (inode numbers, directory order) still reaches it | closed: the per-file write counts were keyed by the host's inode number and forgot a dead file only at the next write, so a new file given the dead one's number inherited its count - 96 times in 45 of 60 seeds, measured - and the sequence changed whenever that count reached the cap, which depended on what else was using the host's disk. They are pruned after every line now, with the owners; the measure gives 0, and two runs of the verifier give the same operations (23232, 4655) |
| E4-030 | Casefolded directories (hierarchy.md section 3, decided 2026-11-11): the root is made with the `casefold` feature and `/home`, `/usr/lib/windows` and `/var/lib/windows` carry `+F`; the driver compares names in them by Unicode folding, hashes them as Linux does for htree, inherits the flag on mkdir and refuses a name that collides by case; the torture's oracle is Linux on a casefolded directory. | closed (2026-11-16): a casefold volume (utf8-12.1) mounts, and in a directory with the casefold flag names are compared folded as Linux's utf8 nfdicf folds them (`kernel/fs/utf8fold.c`, tables generated from the Unicode 12.1 database by `scripts/dev/make-utf8-fold.py`, held to Python's NFD of the full case folding on all 295,466 code points 12.1 assigns by `verify-utf8fold.py`); the htree hash is the folded name's, a directory made in a casefolded one inherits the flag, a name that collides by case is EEXIST. chattr +F works (FS_IOC_GETFLAGS/SETFLAGS through VFS getflags/setflags) under Linux's rules - a casefold volume, a directory, an empty one; any other flag is EOPNOTSUPP rather than stored and not enforced. A strict volume is written: a name that does not fold is EINVAL where a casefolded directory would take it (a lookup of one is ENOENT here, EINVAL on Linux - nothing can be found under a name nothing could be made with). The root is made with the feature and `/home`, `/usr/lib/windows`, `/var/lib/windows` carry +F (`make-boot-disk.py`; e2fsck -D reindexes what they already hold and e2fsck -n is the check that no two names collide). The boot self-test writes `/home/MixedCase.txt` and reads it back as `mIXEDcASE.TXT`, and does not find `/etc/vibeos/ROOT` beside `root`; the gate asserts both, and that debugfs lists the name with its case. `scripts/dev/ext4-casefold.py` holds the driver to a model and to e2fsck's own casefold rules, strict volumes included, and finds every file again by another spelling through the index e2fsck -D builds; `cases/fs-utf8fold.txt`, `ext4-casefold.txt`, `ext4-casefold-write.txt`, `ext4-casefold-boot.txt` and `ext4-casefold-boot-write.txt` go red |
| E4-029 | No wall clock: files the kernel writes are dated 1970, and `CLOCK_REALTIME` is the time since boot | **closed 2026-11-10**: the kernel reads the CMOS clock once at boot (`rtc.c`, assumed UTC) and the wall clock is that plus the ticks since. A file's times, `CLOCK_REALTIME` and its kin, `time()`, the IPC times and `NtQuerySystemTime` are the time of day; `CLOCK_MONOTONIC` and the performance counter stay time since boot. An absolute time on a realtime clock - a glibc timed wait's futex, a timerfd, a POSIX timer - is taken back to ticks since boot. Gated: `rtc_not_read`, `rtc_wall_clock_wrong`, and `root_file_time_wrong` from the time debugfs reads on the guest's file; host test for the realtime futex deadline. Nothing sets the clock |

## Step 4: ext4 as the root - first half done 2026-11-08

- **The disk**: the gate's boot disk is a disk now, not a bare ESP:
  `scripts/make-boot-disk.py` puts an MBR in front of the ESP that
  `make_esp_image.py` builds (partition 1, type 0xEF) and an ext4 partition
  beside it (partition 2, type 0x83), made by the host's `mkfs.ext4 -L
  vibeos-root -d` from the hierarchy's tree. OVMF boots the 0xEF partition,
  the FAT driver takes the first partition as the boot volume, and the storage
  scan finds the second.
- **The mount**: the scan's volume whose label is `vibeos-root` is attached
  at `/sysroot`, writable and journalled (`hw_is_native_root`, by label, not
  "the first ext4": no wrong-volume fallback). The scan also finds the boot
  partition again; the mount table gets the boot mount for it, not a second
  FAT over the same sectors - the first boot with the partition lost every
  exec to that.
- **Proved**: the guest reads the marker the build put in the root and writes
  a file there; after the boot the gate cuts the partition out of the disk,
  replays and checks it with `e2fsck`, and reads the file back with `debugfs`
  (`root_volume_not_clean`, `root_volume_lost_the_guests_file`,
  `native_root_not_mounted`, `native_root_not_read`). **E4-015 closed.**
  (The bare-ESP layout this fell back to without `mkfs.ext4`, and
  `VIBEOS_SMOKE_ROOT=0`, are gone since 2026-11-11: E4-022.)
- **Sabotage**: `ext4-root-boot.txt` (the label not recognised: red,
  `native_root_not_mounted`) and `ext4-root-write-boot.txt` (a partial-block
  write dropped: red, `root_volume_lost_the_guests_file`; a first version that
  dropped whole-block writes went NOT RED, because the guest's file is
  thirteen bytes).
- **The root at `/`** (2026-11-08): the ext4 partition is attached at `/`
  and the ESP at `/boot/efi`. The kernel keeps two mounts where it had one:
  `g_rootfs`, the root - exec, the page cache, relative paths - and
  `g_bootfs`, the ESP, which the kernel itself reads (INIT.ELF, the swap
  file, the loop images, the write proof). The self-test's FAT exercises -
  the large file, the long name mtools reads back, the truncate, rename and
  rmdir the consistency check judges - write under `/boot/efi`, or they
  would have been testing ext4. For this part the root image carries a copy
  of the ESP's tree, so every `EFI/BOOT/...` path still resolves; the gate
  asserts `native_root_not_mounted` and `esp_not_at_boot_efi`, both with a
  sabotage case that goes red.
- **The programs in `/usr/bin`** (2026-11-08): the build puts every program
  of `EFI/BOOT` in the root's `/usr/bin`, and init's service table and
  `PATH`, the native shell, the self-test, the test programs that exec
  themselves or BusyBox, and the corpus scripts name `/usr/bin/...`. The root
  no longer carries `EFI/`: what stays on the ESP alone is what the firmware
  and the kernel read themselves - the loader, the kernel, INIT.ELF, the loop
  images, the swap file. A boot runs every program from `/usr/bin`, `/corpus`
  or `/win`. **Step 4 is done**, with the open items below.

### Open after step 4

| ID | What | Status |
|---|---|---|
| E4-021 | The programs keep their ESP names (`BUSYBOX.ELF`, `SVC_OK.ELF`): the gate recognises many of them by those names. Lower-case command names without the extension are a rename across the gate | **closed 2026-11-21** ([shell/s3.md](../../shell/s3.md)): BusyBox and its applets, `login` and init have their names on the root; the test programs are in `/usr/lib/vibeos/test`, on a development root only |
| E4-022 | The ESP still carries the programs, so that the bare-ESP layout (`root_absent`, `VIBEOS_SMOKE_ROOT=0`) boots; once nothing needs that layout, the ESP holds only what the firmware and the kernel read | **closed 2026-11-11**: the gate's ESP is built by `make-root-tree.py --esp --test-images` - the loader, the kernel, INIT.ELF, the swap file and the filesystem images the kernel mounts as loop devices - and the programs are on the root alone. The bare-ESP layout is gone: it had started no program since they moved to `/usr/bin` (2026-11-08), which a boot with `VIBEOS_SMOKE_ROOT=0` showed (`not-found path=/usr/bin/SELFTEST.ELF`); the gate needs `mkfs.ext4` and says so. The `.iso` is still the whole ESP and reaches `BOOT_OK`, not a program |
| E4-023 | `/lib`, `/lib64`, `/corpus`, `/win` and `/etc` are copied to the root as the ESP has them: `/lib` is a directory, not the alias of `/usr/lib` the hierarchy asks for, the test fixtures are in the production tree (F1), and the NT files are not yet in `/usr/lib/windows` | **closed 2026-11-10**: init reads `/etc/vibeos/services` when the root has one and runs its built-in self-test table only when it does not; the kernel types the self-test's script into the console only then too. `make-root-tree.py --production` - the VM images - leaves out the test programs (a list of what to keep, so a new test program is left out by default), `/corpus` and the test `.exe`s, and names the shell as the only service: a VirtualBox VM is at its prompt about ten seconds after power-on, against 166 s of self-test before. CI boots the `.vdi` and requires `NATIVE_INIT_MANIFEST file 1 0`. `/lib`, `/lib64`, `/bin`, `/sbin` and `/usr/sbin` are links into `/usr` since 2026-11-10 (the loaders and libraries live in `/usr/lib`; exec follows the link to a program's interpreter, `root-lib-alias-boot.txt` red). The Windows system files are in `/usr/lib/windows` (C:\Windows) and the hives in `/var/lib/windows` since 2026-11-10 (WO-106). Nothing of E4-023 is left |
| E4-024 | INIT.ELF is read by the kernel from the ESP, not from the root: init is the one program that does not come from `/usr/bin` | **closed 2026-11-09**: with a native root the kernel reads `/usr/bin/INIT.ELF` from it; the ESP's copy is read only when there is no root (the `.iso`). Gated (`init_not_from_root`, `ext4-root-init-boot.txt`, red) |
| E4-025 | The VM images (`scripts/make-vm-image*`) are still a bare ESP: only the gate's disk has the root partition | **closed 2026-11-09**: the root's tree is `scripts/make-root-tree.py`, used by the gate and the images alike, and the `.vdi`/`.vmdk`/`.ova` carry the whole disk - MBR, ESP, ext4 root. CI boots the `.vdi` and requires the root mounted at `/`; the same check on the bare ESP fails. The `.iso` stays the ESP alone: a CD holds no second partition |

## Step 3: the journal (jbd2, ordered mode) - done 2026-11-07

- **What it does** (`kernel/fs/ext4_journal.c`): every operation that changes
  the volume is one transaction. A metadata block it changes is copied into the
  next block of the log on its first write, and every later read and write of
  it - the writer's and the reader's helpers' - is answered there
  (`ext2_sec_read`, `ext4_j_meta_write`): the block cache is write-back, so a
  block written in place can reach the disk before the commit. A file's data is
  written in place first (ordered mode), except over a block this transaction
  freed, which the last commit may still call metadata: that is logged
  (`ext4_j_freed`). At the end, five flushes: RECOVER and the descriptors and
  logged copies; the commit block and the journal superblock pointing at it;
  the checkpoint; the journal emptied; RECOVER cleared. jbd2's format with v3
  checksums, which the driver turns on (and 64-bit tags) the first time it
  writes a journal mkfs made with none, as Linux does.
- **Replay** at mount, for a volume that says RECOVER, on a device that takes
  writes (one that does not is still refused): the scan, revoke and replay
  passes jbd2 has, the log wrapping, 64-bit and 32-bit tags with and without
  checksums, escaped blocks; a tag whose checksum does not match is skipped and
  counted (`bad_tags`, as jbd2 does), a commit whose checksum does not match
  ends the log. **E4-006 and E4-007 closed.**
- **The oracle**, by tools that are not ours:
  - `scripts/dev/verify-ext4-powercut.sh`: a 16 MiB volume `mkfs.ext4` made,
    a script of 29 single operations (create, append, mkdir, rename, link,
    symlink, chmod, unlink, truncate into a block, rmdir, whole-file replace of
    a file with an extent leaf, which frees a leaf and writes data in one
    transaction) run on a device that takes the first n sector writes and drops
    the rest silently. For every n: the driver replays what is left and
    `e2fsck -fn` must call it clean; `e2fsck -fy` replays the same image from
    the format alone and `e2fsck -fn` must call that clean; both trees, listed
    with every file's crc, must be the same, and must be the state before or
    after the operation the cut fell in - never a mixture, never a state
    undone. 4,600 writes; `check.sh` runs every 23rd, the nightly
    (`ext4-powercut`) every one.
  - `verify-ext4.sh` replays journals debugfs wrote (`jo`, `jw`, `jc`), with
    the tags it writes by default and with v3 checksums: a transaction of two
    blocks, one revoking the second, one never committed. The replay must write
    the first block, leave the revoked one and the uncommitted one, be clean,
    and agree with `e2fsck -fy` on the same image.
- **What the sweep found**, each before it was written down:
  - the logged copy of the superblock went home without RECOVER, so the
    checkpoint cleared the flag under a full journal and e2fsck refused it
    ("needs_recovery flag is clear, but journal has data"); setting the flag
    again after the checkpoint was not enough, because the cache evicts the
    checkpoint's sectors when it likes. The logged copy carries RECOVER now;
  - the superblock's two sectors reached the disk in slot order, not together,
    and a cut between them left a superblock with a checksum neither half
    matches. The cache flushes in order of sector now, and the superblock is
    written last before every flush;
  - a truncate zeroed the tail of the block it keeps in place, ahead of the
    commit, so a cut left the old size over zeros. It goes through the log.
- **The device model**: what a disk writes whole is its physical sector, 4 KiB
  on anything current, so a cut finishes the 4 KiB run the last write was in.
  With 512-byte atomicity the superblock could be torn by any writer - E4-017.
- **Not atomic, by design**: an overwrite in place. Ordered mode writes data
  where it lives, so a cut in the middle of one leaves some of each, as on
  Linux; the sweep's script appends and replaces and never overwrites, and
  that is said in the script.
- **Sabotage**: `scripts/dev/cases/ext4-journal.txt` (8) and
  `ext4-journal-writer.txt` (2), all red - data over a freed block in place,
  a read not answered from the log, a block logged without its contents, a
  revoke ignored, a tag checksum wrong, the logged superblock without RECOVER,
  the journal emptied before the checkpoint is durable, the commit before the
  log, a free not told to the journal, the truncate's tail in place. One more,
  the superblock put home among the other blocks rather than last, went NOT
  RED: the sorted flush already covers it at this size, and it is kept in the
  case file as a comment saying so.

## Open after step 3

| ID | What | Status |
|---|---|---|
| E4-016 | One operation is one transaction with five flushes, emptied at once: no group commit, no asynchronous checkpoint, no reuse of the log across transactions. Correct and slow; a write-heavy load pays a flush per call | closed (2026-11-17): the log is kept across transactions (2026-11-16) - each appended after the last, two flushes to commit, its blocks home without one, the log emptied only when the next might not fit or when the volume is settled - and transactions are grouped, under Linux's contract (decided 2026-11-16): a transaction stays open across operations and is committed when a quarter full, when older than five seconds, on fsync/fdatasync/sync/O_SYNC (two flushes, the log left as it is), and from core 0's idle loop for one nobody else commits (`vibeos_fs_tick_all`); userland's end settles every volume (`vibeos_fs_settle_all`), committed and the log emptied. 4,000 small operations took 8 flushes, where they took 8,027 with one commit each and 20,005 with the log emptied each time. A data write over a block the live log holds is logged rather than written in place, so a replay applies it after the older copy, as Linux's revoke records would. The power-cut sweep cuts at every one of 3,837 writes, its script carrying fsync lines and an idle line (the clock six seconds on and the tick), and holds every cut to a state the script passed through and not older than the last fsync or tick that returned; `cases/ext4-journal-lazy.txt` and `cases/ext4-group-commit.txt` go red eight ways |
| E4-017 | The block layer writes one 512-byte sector at a time, so a structure across two sectors (the superblock, whose checksum is in the second) is atomic only if the device writes a 4 KiB run whole. The flush's order makes it one run; a multi-sector write in the blockdev interface would make it one command | closed (2026-11-14): the block device interface has `write_many`, and a flush gives it each run of consecutive dirty sectors up to 4 KiB as one command - the superblock's two sectors above all; the boot disk's cache (FAT's, which ext4's root shares) is given the disk's multi-sector write. Without `write_many` a device is written a sector at a time as before. `test_blockcache_runs` holds a flush of sectors 3, 10 and 2 to two commands (2+2, 10+1) and the bytes; `cases/blockcache-runs.txt` goes red three ways. The host exerciser's device keeps one sector a call, so the power-cut sweep's model is unchanged |
| E4-018 | A transaction logs at most 384 blocks (the volume state's table). An operation that needs more is refused with ENOSPC part-way, and what it had done is committed, as a failed operation was left before the journal (counted, `log_full`). Nothing in the script or the boot reaches it | closed for the operation that reached it: freeing a file - unlink, rename over it, the last close of an open orphan, a mount finishing one - and shrinking one free blocks from the end in pieces, and commit once a transaction is half full; before the first such commit the file goes on the orphan list, so a stopped machine has its next mount finish the job (a truncate sets the new size first, and a mount frees past the size of a listed file that still has names, as Linux does). Reproduced first: a 390 MB file over 534 groups of 768 blocks, whose unlink returned failure having removed the file. `verify-ext4.sh` unlinks and truncates it and cuts the power at seven points through each; `cases/ext4-bigfree.txt` goes red three ways (one transaction, no orphan list, size after the blocks). Any other single operation that needs more than the cap is still refused with ENOSPC - none is known: a write is cut into 4 KiB pieces by the Linux handler |
| E4-019 | No orphan list: a file whose last name is removed while it is open, and a truncate cut short, are completed by nothing after a crash. The truncate is one transaction, so it is never half done; the open-unlinked file is the gap | closed: a file whose last name goes (unlink, or rename over it) while an open description holds it keeps its inode and blocks, reads and writes through the description, says nlink 0, and is put on the volume's orphan list (s_last_orphan, chained through i_dtime) in the same transaction. The last close frees it and takes it off the list (`release_node`, a new VFS op called by the open-file layer, which answers the driver's "is this node open" through `vibeos_fs_set_open_query`); a mount frees whatever a stopped machine left there, including an orphan Linux made. `verify-ext4.sh` checks the three ends against e2fsck and the free counts (`cases/ext4-orphan.txt`, four cases). Limits: 32 kept files per mount, after which a file goes at once as before; a block-mapped orphan is left for e2fsck; tmpfs keeps such a file the same way since the follow-up (in memory only, nothing to recover), and stat, statx and NT's standard information report its nlink of 0 instead of rounding it to 1 (`unlinked` on the node and on the stat). A deleted inode's dtime is never below the inode count now - e2fsck reads that as a list link |
| E4-020 | An external journal, a block-mapped one (ext3's), v2 checksums and fast commits are not written - the volume is mounted read-only - and a volume needing a replay of one is refused | closed (2026-11-14) for ext3's journal: a block-mapped journal inode is found through its block map (the reader's walk, the inode kept beside the log) instead of being refused, so an upgraded ext3 volume is written rather than mounted read-only, its log upgraded to v3 checksums on first write as Linux does; `verify-ext4.sh` writes such a volume and cuts the power at a stride of points, the driver's replay and e2fsck's agreeing on a clean volume and some cut needing a replay; `cases/ext4-ext3-journal.txt` goes red twice. Out of plan, with the reason: an external journal (a second device this kernel never hands a volume), fast commits (a second log format, which Linux writes only when asked), and replaying a log with v2 checksums (Linux has written v3 since 2014, and no tool here makes a v2 log to test against) |

## Open after step 2

| ID | What | Status |
|---|---|---|
| E4-007 | No journal: a power cut between the steps of an operation (inode before entry, entry before count) leaves a volume e2fsck must repair; the order is chosen so that the damage is a leak or a count, not a dangling name | **closed in step 3** |
| E4-008 | A tree Linux grew to depth 2 (more than 1360 extents) is read, and a write that would change it is `EFBIG` (a write that reaches the cap is first short, then `EFBIG`; the torture of step 5 keeps its files under it); a block-mapped file on an ext4 volume is read, and writing or removing one is `EOPNOTSUPP` | closed 2026-11-14: removing a block-mapped file - unlink, rmdir, a rename over one and a mount's orphans free its direct blocks and its single, double and triple indirect trees, checked in `verify-ext4.sh` against an ext3 volume upgraded to ext4 (free counts held to the same volume made empty; `cases/ext4-blockmap.txt` red four ways); such a release is one transaction, so one that outgrows it is ENOSPC as before E4-018. Writing or truncating a block-mapped file, and growing a block-mapped directory, convert it to extents first (2026-11-14) - the same blocks, its indirect blocks given back, as `chattr +e` does - and `verify-ext4.sh` holds the bytes debugfs reads to the same writes made on the host, with every changed file and the grown directory extent-mapped after; four more sabotage cases go red, and one is a note (a guard this volume is too small to reach). Trees with index levels are changed as a window (2026-11-14): a file whose tree has an index level loads only the up-to-three neighbouring leaves an operation touches and writes back those leaves and their parent's entries, the root growing into an index block under it and a full index block splitting in two, so a file is no longer held to the 1,360 extents ext[] can hold - two index levels, about 460,000 extents on 4 KiB blocks, and EFBIG past that where Linux grows a third. `verify-ext4.sh` changes and cuts a file mkfs.ext4 built two levels deep and grows one to two index blocks, 142 leaves and 8,000 extents, against the bytes and the free counts; the torture's per-file write cap was raised so its seeds make such trees against Linux; `cases/ext4-deep.txt` goes red four ways, and two are notes (one guard this driver cannot reach, one clamp removed as equivalent). The conversion lays a block-mapped file's runs into leaves one after another as the walk finds them, so it too is held to two index levels and not to the writer's list: a 3,000-run file on the upgraded volume converts into a tree two index levels deep, checked against the bytes, and three more sabotage cases go red. It stays one transaction - ext4 has no state between the two forms - so a conversion the log could not hold is refused with ENOSPC before anything changes |
| E4-009 | An `ext_store` that finds no room for a leaf after the data blocks were written leaks those blocks (the tree is not updated); a write that fails half-way through an allocated run leaves the unwritten rest of that run reading as stale data. Both only on ENOSPC or an I/O error | **closed 2026-11-11**: a write keeps the runs it took (up to 64, then it returns short) and gives them back if `ext_store` refuses; a block of a fresh run that fails takes the rest of the run out of the file (`ext_punch`), or zeros it if the list cannot split. Both reproduced first: four blocks marked in use and named by nothing, and 126,480 bytes of a deleted file read back through a file grown after a half-failed write - which e2fsck calls clean. Gated in `verify-ext4.sh` (`leaf_enospc_leaked_blocks`, `failed_write_left_stale_data`), sabotage cases red |
| E4-010 | The rule that a `BLOCK_UNINIT` group's bitmap holds other groups' tables that lie inside it (flex_bg) is coded and untested: this mke2fs puts every table in group 0, which is never `BLOCK_UNINIT`. Block sizes below 4 KiB and 128-byte inodes are refused or untested (1 KiB blocks are coded for, the extent cap there is 336) | closed: 2 KiB blocks join 1 and 4 KiB in the torture (the seed picks one of three). The flex_bg rule is out of plan with the evidence: a `BLOCK_UNINIT` group holding other groups' tables was made by hand with debugfs (`set_bg 4 flags 7`, checksum recalculated) and e2fsck calls it an error - "block(s) in use but group is marked BLOCK_UNINIT" - so no tool makes that volume and the one that checks it refuses it; the code stays, unreached. 128-byte inodes stay read-only: mke2fs makes them only for volumes too small for a root. Found on the way: `bigwrite` demanded a whole write of 3 MiB in one call, and the driver answers short after 64 fresh runs on a fragmented volume - within the contract (POSIX, vfs.h), and unreachable from a program because the Linux handler writes 4 KiB at a time; the exerciser now asks for the rest as a caller would |
| E4-011 | Allocation is first-fit from the parent's group: directories are not spread (Orlov), no preallocation, no delayed allocation; no `fallocate`, hole punching, xattrs, ACLs, `mknod`, project quotas | closed (2026-11-16): `mknod` is done (2026-11-14) - sockets' names and FIFOs (and devices by type) are made without the extents flag, as Linux makes them, checked by debugfs and e2fsck in `verify-ext4.sh` (`cases/ext4-mknod.txt`); `fallocate` is done too - a VFS operation the Linux handler uses where the filesystem has it: allocation gives a range's holes unwritten extents (KEEP_SIZE or growing the file), and FALLOC_FL_PUNCH_HOLE zeroes the partial blocks at its ends and gives the whole ones back, nothing past the end of the file, as Linux; the torture makes all three modes on the host with Linux's own fallocate(2), cuts included, and `cases/ext4-fallocate.txt` goes red four ways; extended attributes are done (2026-11-15) - the twelve Linux calls reach four VFS operations through Linux's namespace rules (user.* on files and directories only, a sticky directory's for its owner, trusted.* the superuser's and hidden from others), and ext4 stores them in Linux's format, in the inode after i_extra_isize and in one external block (sorted entries, entry and block hashes, metadata checksum, a shared block copied rather than changed, freed with the inode's last holder); the torture sets and removes user.* attributes on the host with Linux's own calls, cuts included, e2fsck judges every volume, and `cases/ext4-xattr.txt` goes red where it can - a block shared by two inodes is made only by Linux's deduplication, so the copy-on-write path is not exercised here. Orlov's spreading is done too (2026-11-16) - a directory under the root goes to the group with the fewest directories among those with at least the average of free inodes and blocks, a deeper one stays in its parent's group until that group is crowded, files stay with their directory; `verify-ext4.sh` reads each one's group off its inode number and `cases/ext4-orlov.txt` goes red three ways. Preallocation is done (2026-11-16) - the blocks after a growing file's end are kept for it in memory, as many as the file has from 16 to 2048, and every other allocation steps over them; nothing of it is on the volume, so a cut leaves nothing to repair, and a volume whose free blocks are all reserved forgets the reservations and allocates; two files appended to in turn a block at a time are a few extents each instead of sixty-four (`verify-ext4.sh`), and `cases/ext4-prealloc.txt` goes red four ways. POSIX ACLs are stored (2026-11-16) - system.posix_acl_access and _default through the same calls, validated as Linux validates them (`kernel/fs/acl.c`), kept by ext4 in its own shorter format, an access list setting the mode and a chmod changing the list, each in the transaction of the other, a list the mode says all of not kept, a default list a directory's only; the torture sets well-formed and malformed lists on the host through Linux's attributes and chmods afterwards, cuts included, and `cases/ext4-acl.txt` and `cases/fs-acl.txt` go red. What is not here moved to the security milestone by decision (2026-11-16, next-steps.md, "Security"): enforcing the lists, and a new file inheriting its directory's default list; until then a list is a record of intent the kernel keeps faithfully and does not act on. One consequence widens rather than narrows (review v10, M-154): with a mask the mode's group bits are the mask, as Linux has them, and permission is asked of the mode alone, so the owning group gets the mask instead of group_obj & mask - with u:bob:rw, g::r-- and mask rw-, every member of the owning group may write. Writing group_obj & mask into the mode instead was tried and refused: the volume would differ from Linux's and the torture compares modes with Linux's; `test_acl_mode_mask` pins the mode as Linux writes it. The fix is in the permission check, with enforcement |
| E4-012 | A node's id is an inode number and the node carries no generation: one held across the last unlink may name another file later (`getattr` says ENOENT while the inode is free). The same gap as FAT's | **closed 2026-11-11**: a node carries `gen`, the inode's i_generation, and an open description keeps it; the ext2/ext4 driver refuses a node whose inode has no links, no type, or another generation - on read, write, truncate, getattr and setattr - so a node held across its file's last unlink no longer reaches the file that takes its number. Reproduced first (the old node read the new file's bytes); gated (`stale_node_reached_another_file`, `ext4-stale-node.txt` red). The change found three nodes filled field by field (`vibeos_file_node`, fstat's, regular.c's), whose new field arrived as stack garbage and failed every boot; they are zeroed whole now |
| E4-013 | `s_wtime`, `s_mnt_count`, `s_kbytes_written`, the state word and the backup superblocks and descriptors are not maintained (Linux keeps the backups stale too, until resize or e2fsck); atime is not updated by reads | closed for what Linux keeps as it goes: a writable mount counts itself (`s_mnt_count`) and dates itself (`s_mtime`), every superblock store sets `s_wtime` and adds what the mount wrote to `s_kbytes_written`, and a read sets atime as relatime does - once after a change, then not until the next change or a day later. Out of plan, with the reason: the state word (with a journal Linux never clears it while mounted, and a journal-less volume would need an unmount this kernel does not have) and the backup superblocks and descriptors (Linux leaves them stale too, until resize or e2fsck). `verify-ext4.sh` checks each against dumpe2fs and debugfs; `cases/ext4-sbtimes.txt` goes red four ways |
| E4-014 | Stack: a rename is a 1.2 KB frame above the reader's two 4 KiB ones, about 10 KB of the four-page kernel stack. It is the same nest a read of a path makes, plus the frame; making the reader's block buffers the volume's (under `.serialize`) would end it | **closed 2026-11-10**: the extent descent first (2026-11-09); then the directory scan - list and lookup each held a 4 KiB block, nested, and once `C:\Windows` mapped onto ext4 every DLL an NT program loaded listed a directory that way: a Clang Release kernel ran into its guard page (CI, run 42888574428, reproduced locally with the old reader). The scan reads each entry and name a piece at a time and checks the leaf checksum a sector at a time; a file read copies straight into the caller's buffer. Six Clang and six GCC Release boots clean |
| E4-015 | The boot gate does not write to an ext4 volume: the guest's `/ext4` is a read-only loop device. Step 4 mounts a writable one and gates the image the guest leaves with `e2fsck`, as `fat-fsck.py` is for FAT | **closed in step 4** |

## Open after step 1

| ID | What | Status |
|---|---|---|
| E4-001 | A symbolic link is read as a file: a fast link keeps its target in i_block, which read_at maps as block pointers. Pre-existing in the ext2 reader; the fixture has no links | **closed in step 2** |
| E4-002 | A directory leaf block's checksum is checked, but no damaged copy proves it: debugfs has no command that breaks one | closed: `verify-ext4.sh` changes one byte by hand in a leaf of a directory mkfs.ext4 made - in the name of an entry the lookup does not ask for, so only the checksum can refuse the one it does - confirms debugfs now calls the block bad, and requires the lookup to be refused and counted (`cases/ext4-dir-csum.txt` goes red) |
| E4-003 | Uninitialised extents read as zeros, and no fixture has one: mkfs.ext4 -d never writes them | **closed in step 2** |
| E4-004 | The high 16 bits of an extent's start are read, and no fixture is past 2^32 blocks to need them | closed (2026-11-14): `scripts/dev/verify-ext4-huge.sh` makes an 8 TiB sparse volume of 2 KiB blocks (about 500 MB real; the size where mkfs.ext4 needs no meta_bg and the block count passes 2^32), puts a file's block above 2^32 by hand, and requires the driver to read its bytes and to allocate the next block above 2^32 too, with e2fsck clean after; two sabotage cases (the reader's and the writer's high half) go red. Run by hand, not by check.sh: a watchdog kills it past 2 GiB of real blocks, after an exerciser that wrote the mapped image back in full once made it 333 GB |
| E4-005 | htree is read linearly: a lookup in a directory of a million entries reads all of it | closed for reading (2026-11-14): a lookup in a directory with an htree reads the blocks the name's hash leads to - Linux's legacy, half-MD4 and TEA hashes, signed or unsigned as the superblock says, up to two index levels - and falls back to the linear scan for anything it cannot use (a hash run spilling into the next leaf, a siphash directory). `verify-ext4.sh` walks a directory e2fsck -D indexed with each hash, names with the high bit set among them, and requires every name found and every lookup answered by the index; `cases/ext4-htree.txt` goes red five ways. The first change to such a directory still removes its index (dir_dedex), so from then on its lookups are linear until e2fsck -D rebuilds it: writing an htree is not done |
| E4-006 | A volume with RECOVER set is refused, not replayed | **closed in step 3** |

## Speed, 2026-12-04

A whole block is read into the caller's buffer in one block-cache call (`ext2_read_part`); it was eight calls of 512 bytes and two copies. Mapping glibc's 2 MiB libc took about 1.5 s of every dynamic glibc program under TCG: sqlite-glibc went from 6.1 s to 0.8 s, lua-glibc from 4.0 s to 0.6 s, and the kernel CLI is ready about 50 s sooner. `cases/ext2-whole-block-read.txt` goes red two ways under `verify-ext4.sh`; the host tests read no ext4 file and do not see it.

A listing resumes where the previous call found its entry (#88): getdents asks for entry 0, 1, 2, ... one call each, and every call walked the directory from its first block. The cursor is the volume's - calls into one are serialised, the read-only ext2 table included now - and any metadata write moves `meta_gen`, which retires it. `cases/ext2-list-cursor.txt`: resuming one entry late hangs the suite; dropping the generation check is NOT RED, because no test changes a directory in the middle of listing it.
