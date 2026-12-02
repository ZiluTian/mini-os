# Appendix C — The disk format

The on-disk filesystem (the `UnixFs`, Chapters 14–15) is an 8 MB image —
a file on the host, or a pure-RAM image when the disk path is `"ram"`.
The whole image lives in the kernel as one `std::vector<u8>`; reads and
writes are direct offsets into it, and the *image file* is the persisted
state (flushed on close/exit — that is what `fs_disk_persistence_roundtrip`
proves, Chapter 21). So the format is *exactly what you can read with a
host tool* — Chapter 23's first exercise does precisely that.

## The constants

```cpp
constexpr u32 FS_BS = 1024;             // block size
constexpr u32 FS_BLOCKS = 8192;         // 8 MB image
constexpr int FS_NINODES = 128;         // inodes, period
constexpr u32 FS_MAGIC = 0x4D494E46;    // "MINF"
constexpr int INO_PER_BLOCK = FS_BS / 64;  // 16 inodes per table block
```

Little-endian, binary-packed throughout. Inode numbers are **1-based**
(inode 0 exists and is never allocated).

## The block map

```
block   what
──────  ───────────────────────────────────────────────
    0   SuperBlock (44 bytes; rest of block unused)
    1   inode bitmap     (128 bits = 16 bytes, rest unused)
    2   block bitmap     (8192 bits = 1024 bytes — exactly one block)
  3..9  inode table      (128 × 64 B = 8 blocks of 16 inodes each)
10..8191  data blocks    (allocated by inode demand, via the bitmaps)
```

`format()` reserves blocks 0–9, marks inode 1 used, and creates the root
directory: inode 1, `type = 2`, `links = 2`, `mode = 0x40ED` (dir +
rwxr-xr-x), one data block holding exactly two DirEnts: `.` and `..`
(size 64). The free counters start at `free_inodes = 127`,
`free_blocks = 8192 − 11 = 8181`.

## The SuperBlock (44 bytes, block 0)

| offset | size | field | value at `format()` |
| --- | --- | --- | --- |
| 0 | 4 | `magic` | `0x4D494E46` |
| 4 | 4 | `nblocks` | 8192 |
| 8 | 4 | `bs` | 1024 |
| 12 | 4 | `ninodes` | 128 |
| 16 | 4 | `ibitmap_block` | 1 |
| 20 | 4 | `bbitmap_block` | 2 |
| 24 | 4 | `ino_table0` | 3 |
| 28 | 4 | `root` | 1 |
| 32 | 4 | `free_inodes` | (count) |
| 36 | 4 | `free_blocks` | (count) |
| 40 | 4 | `created` | tick at format |

`open_image` refuses anything that is not this magic — that is the whole
"no valid filesystem on disk, formatting…" decision at boot (kernel.cpp).

## The Inode (64 bytes)

| offset | size | field | meaning |
| --- | --- | --- | --- |
| 0 | 4 | `mode` | `0x4000` dir \| `0x8000` dev, + rw bits |
| 4 | 4 | `size` | file length in bytes |
| 8 | 4 | `links` | hard-link count (dirs: 2 for `.`/`..`) |
| 12 | 4 | `atime` | last read, in ticks |
| 16 | 4 | `mtime` | last write, in ticks |
| 20 | 4 | `type` | `1` regular file, `2` directory, `3` device |
| 24 | 24 | `data[6]` | **direct** block numbers |
| 48 | 4 | `indirect` | block holding 256 block numbers |
| 52 | 4 | `dev` | device id (type 3 only) |
| 56 | 8 | `pad` | reserved |

**Addressing file data** (`get_block`/`set_block`): data block index
`bi` < 6 lives in `data[bi]`; `bi` ≥ 6 lives in
`indirect[bi − 6]`. One level of indirection, 256 slots:

```
max file = 6 × 1 KB (direct) + 256 × 1 KB (indirect) = 262 KB
```

That ceiling is what `fs_large_file_direct_and_indirect` (Chapter 21)
straddles deliberately: a 256 KB file must use *both* paths, and the
test verifies every byte back.

## The DirEnt (32 bytes)

| offset | size | field |
| --- | --- | --- |
| 0 | 4 | `ino` — the 1-based inode number |
| 4 | 28 | `name` — NUL-padded, 27 characters max |

A directory's *data blocks* are just arrays of these, 32 per block,
including `.` (itself) and `..` (its parent — the root's `..` points at
itself). `readdir` (Appendix A, #27) walks exactly this array; the
stale-DirEnt pitfall of Chapter 15 (`load_dir` re-reading a block that a
concurrent `dir_add` extended) is a bug in *this* array's management.

## The bitmaps

One bit per inode (block 1) and one per data block (block 2), bit `i` =
block/inode `i`. Allocation is first-set-bit (the `new_block`/`new_inode`
scans); the free counters in the superblock are kept in lockstep. There
is no allocation *strategy* beyond that — a first-fit bitmap is the
whole policy (Chapter 15's design decision: "the disk is small, the
policy stays small").

## Open flags (in memory, not on disk)

`fs.h` — the `O_*` words are a convention between the `OPENF` syscall
and `UnixFs::open_file` (they never touch the image):

```cpp
O_RDONLY = 0x01,  O_WRONLY = 0x02,  O_RDWR   = 0x03,
O_CREAT  = 0x100, O_TRUNC  = 0x200, O_APPEND = 0x400
```

`O_CREAT`/`O_TRUNC` act at open time only; the open `File` persists with
`flags & (O_RDWR | O_APPEND)` — which is exactly why the `O_APPEND`
masking pitfall (Chapter 6) was a real bug: a file opened
`O_APPEND | O_WRONLY` must still *append* on every later write.

## The RAM twin: tmpfs

`/tmp` is a *second* `UnixFs` with `in_ram = true`: the same in-memory
SuperBlock/Inode/DirEnt shapes, but file data lives in a per-inode
`std::vector<u8>` (`ram_data`) instead of image blocks, and there is no
file at all. Its root inode *is* `/tmp` itself — `pick_fs` rewrites
`/tmp/x` to `/x` for it (syscall.cpp) — so paths under `/tmp` resolve in
that fs, everything else in the image-backed rootfs. When the kernel
powers off, tmpfs is gone — that asymmetry is the point (Chapter 15).

## What the host can see

The image is plain bytes, so a host program can:

1. read block 0, check `magic == 0x4D494E46` (little-endian);
2. print the superblock (nblocks, bitmaps, `ino_table0`, root, free
   counters);
3. walk the inode table at blocks `ino_table0 … ino_table0+7`
   (16 × 64 B each) and list the live inodes (`ino_used`'s image: an
   inode is "in use" when its bitmap bit is set);
4. read the root directory (inode 1's `data[0]` block → 32-byte DirEnts)
   and recurse through `bin/`, `etc/`, `www/` — finding, e.g., the
   `MPB1` headers of the stamped programs (Chapter 22) inside `/bin`.

The kernel's own boot does steps 1–4 plus *populate*: `bin/`, `etc/`,
`dev/`, `www/` are created if missing, `/dev/console` and `/dev/null`
registered, `/etc/hosts` and `/www/index.html` written, and — the last
act of boot — every program in `g_programs` stamped into `/bin` as an
MPB1 file (Chapter 22). Boot is therefore *idempotent*: a second boot on
the same image mounts it and skips the work.

---

Back to the chapters: [Chapter 23 — From simulation to silicon](ch23-from-simulation-to-silicon.html).
