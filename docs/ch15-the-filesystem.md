# Chapter 15 — The filesystem

A disk is a dumb sequence of blocks. A *filesystem* is the layer that turns
blocks into *named files with contents*. This chapter builds that layer —
a **Unix-style on-disk format** (superblock, inode table, bitmaps,
directories, direct + indirect blocks) — and its RAM twin, the **tmpfs**
mounted at `/tmp`. It is the biggest single subsystem in the OS, and the
one where "the bytes on disk are a *format*, not an accident" matters most.

## The on-disk format

The image is 8 MB (`FS_BLOCKS = 8192` blocks of `FS_BS = 1024` bytes). The
layout is fixed, and the *superblock* (block 0) records it:

```
block 0        superblock
block 1        inode bitmap  (which of the 128 inodes are in use)
block 2        block bitmap  (which of the 8192 blocks are in use)
blocks 3..     inode table   (128 inodes, 64 bytes each, 16 per block)
...            data blocks   (file contents)
```

```cpp
// fs.h
struct SuperBlock {
    u32 magic;        // 0x4D494E46 ("MINF")
    u32 nblocks;      // 8192
    u32 bs;           // 1024
    u32 ninodes;      // 128
    u32 ibitmap_block;   // 1
    u32 bbitmap_block;   // 2
    u32 ino_table0;      // 3
    u32 root;           // 1 (the root directory's inode)
    u32 free_inodes;
    u32 free_blocks;
    u32 created;
};

struct Inode {
    u32 mode;      // 0x4000 dir | 0x8000 dev, + rw bits
    u32 size;      // bytes (for regular files)
    u32 links;     // link count (dirs: 2 + number of subdirs)
    u32 atime;
    u32 mtime;
    u32 type;      // 1 reg, 2 dir, 3 dev
    u32 data[6];   // direct block pointers
    u32 indirect;  // one-level indirection (256 block numbers)
    u32 dev;       // device id for type 3
    u32 pad[2];
};
static_assert(sizeof(Inode) == 64, "Inode must be 64 bytes");

struct DirEnt {
    u32 ino;
    char name[28];
};
static_assert(sizeof(DirEnt) == 32, "DirEnt must be 32 bytes");
```

An **inode** is the *metadata* of a file: its type, size, link count,
timestamps, and — crucially — *where its data lives*. The data is addressed
two ways (the classic Unix scheme):

- **6 direct blocks** (`data[0..5]`): the first 6 blocks of the file are
  pointed at *directly* by the inode. (6 × 1 KB = 6 KB of "fast" file.)
- **1 indirect block** (`indirect`): a block that holds *256 block numbers*
  (`u32[256]`), each pointing at a data block. This extends a file to
  6 + 256 = 262 blocks (262 KB) without a second level of indirection.

A **directory** is a *regular file* whose contents are a sequence of
`DirEnt`s (32 bytes each: `ino` + 27-char name + NUL). "Listing a directory"
is "reading the file's bytes and interpreting them as `DirEnt`s." There is
no special "directory block" — a directory *is* a file, and its "blocks"
hold `DirEnt`s. That is the Unix "everything is a file" idea at the
*filesystem* level.

> **Design decision. Direct + one-level indirect, no double-indirect.**
> A full Unix filesystem (ext2) has 12 direct + single + double + triple
> indirect pointers, supporting multi-GB files. We have 6 direct + 1
> indirect (262 KB max file). Why so small? Because the *image* is 8 MB and
> the *machine* is 32 MB — a file bigger than the image is meaningless, and
> a 262 KB cap is plenty for every "file" this OS holds (the `/bin`
> binaries are ~40 bytes each, `/etc/hosts` is 62 bytes, `/www/index.html`
> is ~250 bytes). The point of the chapter is the *structure* (superblock,
> inodes, bitmaps, direct+indirect), not the *capacity*. We build the
> *shape* of a Unix filesystem at the *scale* this machine needs.

## The whole image lives in RAM

A key simplification (and an honesty note for Chapter 23): the *entire*
disk image is held in a host `std::vector<u8>` (`img`), loaded at boot and
flushed to the file at shutdown. There is no "block device driver" doing
sector I/O — the "disk" is a RAM buffer that *happens* to be persisted to a
file. This means:

- `block_ptr(b)` returns a *host pointer* into `img` (no "read block b"
  latency).
- "Writing to disk" is a `memcpy` into `img` (no device, no seek).
- The image is *only* persisted when `flush()` is called (at shutdown, or
  by `mkfs`). Until then, it lives in RAM.

The *format* is real (the bytes are a genuine on-disk structure, with a
superblock, bitmaps, and inode table); the *device* is simulated (a RAM
buffer). That split — "real format, simulated device" — is the honest
accounting, and it is what makes the filesystem *testable* (a test can
`flush` to a temp file, reopen it, and verify the bytes) without a real
disk.

And the kernel has to know *which* file that disk is. The `Options`
struct grows one last time:

```cpp
    struct Options {
        bool quiet = false;
        bool hw_threads = true;
        u64 max_ticks = 0;
        ConsoleSink* sink = nullptr;
        std::vector<std::string> input;
        std::string input_file;
        std::string disk_path = "disk/disk.img";   // new: the host file
    };
```

A path (and the `--disk` flag on the command line), not a constant: a
test can boot on a *fresh throwaway image* — or on `"ram"`, no file at
all (below) — and never touch the repository's `disk/disk.img`
(Chapter 21). At boot, if the file is not a valid image yet, the kernel
`mkfs`-es it (the `mini-os mkfs` command does the same thing by hand).
With this field, `Options` is complete: seven fields, each earned in the
chapter where its reason became obvious.

## `mkfs`: formatting an image

`UnixFs::format` creates a fresh filesystem (the `mini-os mkfs` command, and
what boot does when no valid image exists):

```cpp
int UnixFs::format(const std::string& path) {
    in_ram = (path.empty() || path == "ram");
    if (!in_ram) {
        img_path = path;
        img.assign((size_t)FS_BLOCKS * FS_BS, 0);
    }

    sb.magic = FS_MAGIC;
    sb.nblocks = FS_BLOCKS;
    sb.bs = FS_BS;
    sb.ninodes = FS_NINODES;
    sb.ibitmap_block = 1;
    sb.bbitmap_block = 2;
    sb.ino_table0 = 3;
    sb.root = 1;
    sb.created = (u32)minos_now_tick();

    ino_used.assign(FS_NINODES, false);
    blk_used.assign(FS_BLOCKS, false);
    for (auto& i : ino_arr) i = Inode{};
    ram_data.clear();

    int ino_blocks = (FS_NINODES + INO_PER_BLOCK - 1) / INO_PER_BLOCK;
    for (u32 b = 0; b < (u32)(3 + ino_blocks); b++) blk_used[b] = true;
    sb.free_inodes = FS_NINODES - 1;
    sb.free_blocks = FS_BLOCKS - (3 + ino_blocks);

    ino_used[1] = true;
    Inode* r = &ino_arr[1];
    r->type = 2;
    r->links = 2;
    r->mode = 0x40ED;
    u32 b = new_block_nosync();
    r->data[0] = b;
    r->size = 2 * 32;
    // ... write the root dir's two entries: "." and ".." (both -> ino 1) ...
    save_meta();
    return 0;
}
```

Walk it:

- **RAM vs. disk.** `in_ram = (path empty or "ram")` — the *tmpfs* is a
  `UnixFs` with `in_ram = true` (no image file; its data lives in
  `ram_data`, below). The *rootfs* is `in_ram = false` (an image file).
- **Superblock.** Fill the `sb` with the format constants (magic, sizes,
  block numbers, root=1).
- **Bitmaps.** `ino_used` (128) and `blk_used` (8192) start empty. Mark
  blocks 0..(2 + ino_blocks) as used (superblock + bitmaps + inode table).
- **Root directory.** Inode 1 is the root: `type = 2` (dir), `links = 2`,
  `mode = 0x40ED` (the dir bits + rw). Allocate a data block for it, set
  `size = 2*32` (two `DirEnt`s), and write the two entries: `.` (→ ino 1)
  and `..` (→ ino 1). (The root's `..` points at itself — there is no
  "above root.")
- **`save_meta`.** Write the superblock, bitmaps, and inode table *into the
  image* (below).

> **Design decision. The root is inode 1, not 0.** Inode 0 is *reserved and
> unused* (it means "no inode" — the `*out = nullptr` sentinel). Inode 1 is
> the root. This is the Unix convention (ext2's root is inode 2, but
> "0 = none, 1 = root" is the simpler rule). Every "is this a valid inode?"
> check is `ino != 0`.

## Inode and block allocation

The bitmaps (Chapter 7's "the bitmap is the state" idea, again) drive
allocation. `new_inode` / `new_block` are first-fit over the bitmaps:

```cpp
u32 UnixFs::new_inode() {
    for (u32 i = 1; i < FS_NINODES; i++)
        if (!ino_used[i]) {
            ino_used[i] = true;
            ino_arr[i] = Inode{};
            sb.free_inodes--;
            sync_ino(i);
            return i;
        }
    return 0;
}

u32 UnixFs::new_block_nosync() {
    for (u32 b = 0; b < FS_BLOCKS; b++)
        if (!blk_used[b]) {
            blk_used[b] = true;
            sb.free_blocks--;
            if (!in_ram) memset(img.data() + (size_t)b * FS_BS, 0, FS_BS);
            return b;
        }
    return 0;
}
```

`new_inode` finds the first free inode (starting at 1, skipping 0), zeroes
its `Inode`, decrements the free count, and *syncs it to the image*
(`sync_ino`). `new_block` finds the first free block, zeroes it (so a fresh
block is *zeroed* — a file's new block must not leak the previous content),
and decrements the free count. (`new_block` = `new_block_nosync` + a
`save_meta`; the "nosync" variant is used in `format`, where a bulk
`save_meta` follows.)

`get_block` is the "where is file-block k" resolver — the direct/indirect
logic:

```cpp
int UnixFs::get_block(Inode* in, u32 bi, bool alloc) {
    u32 ino_num = (u32)(in - ino_arr);
    if (in_ram) {
        // data lives in ram_data; block bookkeeping is implicit
        (void)bi; (void)alloc; (void)ino_num;
        return 1;
    }
    if (bi < 6) {
        u32 b = in->data[bi];
        if (!b && alloc) {
            b = new_block();
            if (!b) return 0;
            in->data[bi] = b;
            sync_ino(ino_num);
        }
        return b;
    }
    if (!in->indirect) {
        if (!alloc) return 0;
        u32 ib = new_block();
        if (!ib) return 0;
        in->indirect = ib;
        sync_ino(ino_num);
    }
    u32* tbl = (u32*)(img.data() + (size_t)in->indirect * FS_BS);
    u32 idx = bi - 6;
    if (!tbl[idx] && alloc) {
        u32 b = new_block();
        if (!b) return 0;
        tbl[idx] = b;
    }
    return tbl[idx];
}
```

For file-block index `bi`:

- **`bi < 6`**: the *direct* case. The block is `in->data[bi]`. If it's not
  allocated yet and `alloc` is set, allocate it (`new_block`), store it in
  `in->data[bi]`, and sync the inode.
- **`bi >= 6`**: the *indirect* case. The block is `tbl[bi - 6]` where `tbl`
  is the 256-entry table in the `indirect` block. If the `indirect` block
  isn't allocated yet, allocate it (now the file "has an indirect level").
  Then, if the specific slot `tbl[bi-6]` is empty and `alloc`, allocate the
  data block and store it.

(`in_ram` short-circuits: the RAM variant keeps data in `ram_data` (a
`map<ino, vector<u8>>`), so there are no "blocks" to resolve — `get_block`
returns a dummy `1` and the data accessors use `ram_data` directly. The
*block bookkeeping* is implicit in the `ram_data` vector's size.)

## Reading and writing data

`read_data` / `write_data` are the "copy bytes to/from the file" primitives
that `fs_read_vop` / `fs_write_vop` (Chapter 14) call. They work in *blocks*
(a file's byte `off` is in block `off / FS_BS`, at offset `off % FS_BS`
within it):

```cpp
s64 UnixFs::read_data(Inode* in, u32 off, u8* dst, u32 n) {
    if (in->type == 2) return -E_ISDIR;
    if (off >= in->size) return 0;
    n = std::min<u32>(n, in->size - off);
    u32 ino_num = (u32)(in - ino_arr);
    u32 cur = off, done = 0;
    while (n) {
        u32 b = cur / FS_BS, offb = cur % FS_BS;
        u32 cnt = std::min<u32>(n, FS_BS - offb);
        if (in_ram) {
            auto it = ram_data.find(ino_num);
            if (it == ram_data.end() || it->second.size() < (size_t)(b + 1) * FS_BS) break;
            memcpy(dst, it->second.data() + (size_t)b * FS_BS + offb, cnt);
            dst += cnt;
        } else {
            u32 blk = get_block(in, b, false);
            if (!blk) break;
            memcpy(dst, block_ptr(blk) + offb, cnt);
            dst += cnt;
        }
        cur += cnt; n -= cnt; done += cnt;
    }
    return (s64)done;
}
```

- **Bounds.** A directory read is `-E_ISDIR` (you can't `read` a directory
  as *data*; you `readdir` it). If `off >= size`, return 0 (EOF). Clamp `n`
  to `size - off` (don't read past the end).
- **Block loop.** Walk the file block by block: for each, compute the block
  number `b` and the in-block offset `offb`, and copy `min(n, FS_BS -
  offb)` bytes (the rest of the current block, or the rest of the request).
  *RAM*: copy from `ram_data[ino]`. *Disk*: `get_block(in, b, false)`
  (no alloc — a read doesn't create blocks) and copy from
  `block_ptr(blk) + offb`.
- **Return `done`** — the bytes actually read (may be less than `n` at EOF
  or a missing block).

`write_data` is the inverse, with the *growth* logic:

```cpp
s64 UnixFs::write_data(Inode* in, u32 off, const u8* src, u32 n) {
    if (in->type == 2) return -E_ISDIR;
    u32 ino_num = (u32)(in - ino_arr);
    u32 end = off + n;
    if (end > in->size) {
        u32 nb_needed = (end + FS_BS - 1) / FS_BS;
        for (u32 b = in->size / FS_BS; b < nb_needed; b++) {
            if (!in_ram && get_block(in, b, true) == 0) return -(s64)E_NOSPC;
            if (in_ram) {
                auto& d = ram_data[ino_num];
                if (d.size() < ram_pad((b + 1) * FS_BS)) d.resize(ram_pad((b + 1) * FS_BS), 0);
            }
        }
        in->size = end;
        in->mtime = (u32)minos_now_tick();
        sync_ino(ino_num);
    }
    // ... block loop: copy src into each (alloc'ing blocks as needed) ...
    return (s64)done;
}
```

- **Grow.** If the write extends past `size`, *allocate the new blocks first*
  (`get_block(in, b, true)` for each new block `b`; for RAM, resize
  `ram_data`). If allocation fails (no free blocks), return `-E_NOSPC`
  ("no space left on device" — *testable*, because the image is a fixed 8
  MB). Then set `size = end` and update `mtime`.
- **Copy.** The block loop copies `src` into each block (alloc'ing any
  missing block, for a write that skips ahead — e.g. a `lseek` then
  `write` leaves a *hole*, which is zero-filled because `new_block` zeroes
  the block).

> **Design decision. A write that skips ahead leaves *zero-filled holes*.**
> If you `lseek` to offset 4000 and `write` 10 bytes, blocks 0 and 1 (the
> bytes before 4000) are *allocated and zeroed* (not "sparse" — they exist,
> full of zeros). That is the *simple* behavior (every byte of a file is
> backed by a block), and it is what a small filesystem does. (A real OS
> would make it *sparse* — the hole is "no block," and a read returns
> zeros. We don't build sparseness; the "hole is zeros" is the honest
> simplification.)

## Directories: `load_dir`, `dir_add`, `dir_del`

A directory's contents are `DirEnt`s in its data blocks. `load_dir` reads
them:

```cpp
int UnixFs::load_dir(Inode* dir, std::vector<DirEnt>& out) {
    if (dir->type != 2) return -E_NOTDIR;
    u32 ino_num = (u32)(dir - ino_arr);
    out.clear();
    u32 nblocks = (dir->size + FS_BS - 1) / FS_BS;
    for (u32 b = 0; b < nblocks; b++) {
        const u8* p;
        if (in_ram) { /* ... */ }
        else { u32 blk = get_block(dir, b, false); if (!blk) break; p = block_ptr(blk); }
        // only the bytes within dir->size hold live entries; a shrunk block
        // keeps stale entry bytes that must not be reported
        u32 take = dir->size - (u32)b * FS_BS;
        if (take > FS_BS) take = FS_BS;
        for (int i = 0; i < (int)(take / 32); i++) {
            DirEnt e;
            memcpy(&e, p + (size_t)i * 32, 32);
            if (e.ino && e.name[0]) out.push_back(e);
        }
    }
    return 0;
}
```

- **Read each data block** of the directory (as above).
- **The `take` guard** — *only* the bytes within `dir->size` are live
  entries. A block that was once full but is now *shrunk* (a `dir_del`
  removed an entry, reducing `size`) keeps *stale* `DirEnt` bytes beyond
  `size`. The `take = dir->size - b*FS_BS` (capped at `FS_BS`) ensures we
  only read *live* entries — not the stale bytes. (This is a subtle
  correctness point: a directory block is *reused*, and its "size" is the
  *file's* size, not the block's. Reading the whole block would report
  ghost entries.)
- **Filter** `e.ino && e.name[0]` — a "valid" entry has a non-zero inode and
  a non-empty name. (An *empty slot* in a block is `ino = 0, name = ""` —
  skipped.)

`dir_add` appends an entry (growing the directory file if needed):

```cpp
int UnixFs::dir_add(Inode* dir, const char* name, u32 ino) {
    // ... name must be < 28 chars ...
    u32 need = dir->size + 32;
    u32 nblocks = (need + FS_BS - 1) / FS_BS;
    for (u32 b = dir->size / FS_BS; b < nblocks; b++) { /* allocate new blocks */ }
    dir->size = need;
    u32 b = (need - 32) / FS_BS, off = (need - 32) % FS_BS;
    // ... write the DirEnt at (b, off) ...
    sync_ino(ino_num);
    return 0;
}
```

It's a `write` of one `DirEnt` at the *end* of the directory file (growing
the file's blocks as needed). `dir_del` is the inverse — it *removes* an
entry by *mem-moving* the subsequent entries forward (closing the gap) and
shrinking `size` by 32 (and freeing any block that becomes empty). (A
directory is a *linked list of entries in a file*; deleting one is a
*memmove* in that file, not a "remove a block." The `memmove` is the
`for (off = idx*32; off+32 < total; off += 32) memcpy(dst, src, 32)` loop in
`dir_del`.)

> **Pitfall we hit — the stale `DirEnt` bytes.** The first `load_dir` read
> the *whole* data block of a directory (`take = FS_BS`), not just the
> bytes within `dir->size`. A test did: `mkdir d`, `touch d/a`, `touch d/b`,
> then `rm d/a` (a `dir_del` that *memmoves* `b` forward and shrinks
> `size`). After the `rm`, the directory block still held the *stale* bytes
> of the old `a` entry *after* `size` (the `memmove` moved `b` into `a`'s
> slot, but the *next* slot — past the new `size` — still had `a`'s old
> bytes). `ls d` reported *three* entries (`a`, `b`, and a *ghost* `a`) —
> the stale bytes. The fix is the `take` guard (above): read only the bytes
> within `dir->size`. **A "file" whose contents are *records* must treat
> *size* as the record boundary, not the block boundary** — a shrunk file
> keeps stale records past its size, and only `size` knows the truth.

## Path resolution: `resolve` and `resolve_parent`

A path (`/bin/cat`, `../etc/hosts`, `f.txt`) is a *sequence of names*.
`resolve` walks it to the *target* inode:

```cpp
int UnixFs::resolve(u32 cwd, const char* path, Inode** out, std::string* last_name_out) {
    bool abs;
    std::vector<std::string> parts;
    split_path(path, &abs, parts);
    u32 cur = abs ? 1 : cwd;
    if (parts.empty()) { *out = &ino_arr[cur]; if (last_name_out) *last_name_out = ""; return 0; }

    for (size_t i = 0; i < parts.size(); i++) {
        const char* nm = parts[i].c_str();
        if (strcmp(nm, ".") == 0) continue;
        if (strcmp(nm, "..") == 0) {
            if (i != parts.size() - 1) {
                std::vector<DirEnt> ents;
                load_dir(&ino_arr[cur], ents);
                for (auto& e : ents) if (strcmp(e.name, "..") == 0) cur = e.ino;
            }
            continue;
        }
        std::vector<DirEnt> ents;
        int r = load_dir(&ino_arr[cur], ents);
        if (r) return r;
        u32 found = 0;
        for (auto& e : ents) if (strcmp(e.name, nm) == 0) found = e.ino;
        if (!found) {
            *out = nullptr;
            if (last_name_out) *last_name_out = nm;
            return 0;                       // not found (caller may create)
        }
        cur = found;
    }
    *out = &ino_arr[cur];
    if (last_name_out) *last_name_out = parts.back();
    return 0;
}
```

- **`split_path`** splits on `/`, records whether the path is *absolute*
  (`abs`), and drops the leading `/` (so `/bin/cat` → `["bin", "cat"]`).
- **Start.** `cur = abs ? 1 : cwd` — absolute paths start at root (inode 1);
  relative paths start at the *current working directory* (the task's
  `cwd`, Chapter 3).
- **Walk.** For each component:
  - `.` — skip (the "current dir" no-op).
  - `..` — go to the *parent* (read the `..` entry of the current dir;
    *except* if it's the *last* component, in which case it's a no-op — a
    trailing `..` doesn't descend).
  - *a name* — `load_dir` the current dir, find the entry with that name.
    If *not found*: **`*out = nullptr`, return 0** — "not found, but the
    *path so far* resolved; the caller (e.g. `open` with `O_CREAT`) may
    *create* it." (This is the "the parent exists, but the last name is
    missing" case — distinct from "the path is garbage.") If found, `cur =
    found` and continue.
- **Result.** `*out = &ino_arr[cur]` (the target), and `last_name_out` =
  the last component (for the "what to create" case).

`resolve_parent` is the "resolve everything *but the last* component"
variant — it returns the *parent* directory and the *last name* (used by
`mkdir`, `create_in`, `unlink`, `rename`). It is `resolve` with the last
component *held back* (the loop runs to `parts.size() - 1`).

> **Design decision. "Not found" returns *0*, not an error.** The
> `*out = nullptr; return 0;` for a missing *last* component is deliberate.
> It lets the *caller* decide: `open(path, O_CREAT)` sees "the parent
> resolved, the last name is missing" and *creates* it; `open(path)` (no
> `O_CREAT`) sees the same and *errors* (`-E_NOENT`). The filesystem
> reports *the fact* (the last name is missing, but the parent is valid);
> the *syscall* applies the *policy* (create or not). This "report the fact,
> let the caller decide" is what makes `O_CREAT` a *syscall* option, not a
> filesystem behavior. (A path whose *parent* is missing is a *real* error,
> `-E_NOENT` from `resolve_parent` — you can't create `a/b/c` if `a/b`
> doesn't exist.)

## `open`, `mkdir`, `create`, `unlink`, `rename`

The *syscall* layer (Chapter 5's `sc_open`, and the directory syscalls)
calls these. `open_file` is the "open or create" entry:

```cpp
int UnixFs::open_file(u32 cwd, const char* path, int flags, Inode** ino_out) {
    Inode* ino = nullptr;
    std::string last;
    int r = resolve(cwd, path, &ino, &last);
    if (r) return r;
    if (!ino && (flags & O_CREAT)) {
        Inode* parent = nullptr;
        std::string name;
        r = resolve_parent(cwd, path, &parent, &name);
        if (r) return r;
        u32 newino = 0;
        if (create_in((u32)(parent - ino_arr), name.c_str(), &newino))
            return -E_NOENT;
        ino = &ino_arr[newino];
    }
    if (!ino) return -E_NOENT;
    if (flags & O_TRUNC) truncate(ino, 0);
    *ino_out = ino;
    return 0;
}
```

- **Resolve.** If the file *exists*, `ino` is set. If it's *missing* (`ino ==
  nullptr`) and `O_CREAT` is set, *create it*: `resolve_parent` (get the
  parent + last name), `create_in` (allocate an inode, add the directory
  entry). If it's missing and *no* `O_CREAT`, `-E_NOENT`.
- **`O_TRUNC`.** If set, `truncate(ino, 0)` — free the file's data blocks
  (below) and set `size = 0`. (The "create-or-truncate" of a `>`
  redirect.)
- **Return the inode.** The `sc_open` (Chapter 5) then builds a `File`
  (with `FS_VOPS`, `ino`, `off = 0`, `flags`) and hands out an fd.

`mkdir_in` / `create_in` are the "make a directory" / "make a file"
primitives (allocate an inode, set its type, add the directory entry; a
directory gets a data block with `.` and `..`). `unlink` / `rmdir` remove
(a file: free its data blocks + indirect block + the directory entry + the
inode; a directory: only if *empty* — `children.size() <= 2` (just `.` and
`..`) — then free its blocks + entry + inode). `rename` moves a directory
entry from one directory to another (and, if the moved thing is a
*directory*, fixes its `..` to point at the *new* parent).

`truncate` is the "free the blocks past `size`" primitive:

```cpp
void UnixFs::truncate(Inode* in, u32 size) {
    if (size >= in->size) return;
    u32 keep_blocks = (size + FS_BS - 1) / FS_BS;
    for (u32 b = 0; b < 6; b++)
        if (b >= keep_blocks && in->data[b]) { free_block(in->data[b]); in->data[b] = 0; }
    if (in->indirect && !in_ram) {
        u32* tbl = (u32*)(img.data() + (size_t)in->indirect * FS_BS);
        bool indirect_needed = false;
        for (u32 i = 0; i < 256; i++) {
            if (6 + i >= keep_blocks && tbl[i]) { free_block(tbl[i]); tbl[i] = 0; }
            if (6 + i < keep_blocks && tbl[i]) indirect_needed = true;
        }
        if (!indirect_needed) { free_block(in->indirect); in->indirect = 0; }
    }
    // ... RAM: resize ram_data ...
    in->size = size;
    sync_ino(ino_num);
}
```

It frees every data block *past* `size` (the direct blocks `data[b]` with
`b >= keep_blocks`, and the indirect blocks `tbl[i]` with `6+i >=
keep_blocks`), and — if *no* indirect block is kept — frees the `indirect`
block itself. (A `truncate` to 0 frees *all* the file's blocks — the
`>` redirect's "start fresh.")

## The tmpfs: the RAM twin

The **tmpfs** is a `UnixFs` with `in_ram = true`. It is *the same code* as
the rootfs — same `UnixFs`, same `Inode`/`DirEnt`, same `read_data`/
`write_data` — except:

- **No image file.** `in_ram` means `img` is unused; the data lives in
  `ram_data` (a `map<ino_num, vector<u8>>` — each file's bytes, contiguous,
  padded to a block boundary).
- **No "blocks" to resolve.** `get_block` returns a dummy; the data
  accessors use `ram_data[ino]` directly. The *block bookkeeping* (the
  `data[6]` / `indirect` pointers) is *implicit* in the `ram_data` vector's
  size.
- **No `flush`.** `flush` is a no-op for RAM (there is nothing to persist;
  the tmpfs is *gone* at power-off — that is what "tmp" means).

The tmpfs is *mounted at `/tmp`* — not a real "mount," but the `pick_fs`
routing (Chapter 5/6): any path starting with `/tmp` goes to the tmpfs;
everything else goes to the rootfs. So `/tmp/hello.txt` is a *tmpfs* file
(RAM, gone at power-off) and `/etc/hosts` is a *rootfs* file (disk,
persisted). *Two filesystems, one namespace, decided per-path* — the "mount
point" is the `pick_fs` prefix check.

> **Design decision. The tmpfs is a `UnixFs`, not a new type.** The "RAM
> filesystem" is *the same code* with a flag (`in_ram`), not a separate
> class. That is deliberate: it means the *format* (inodes, `DirEnt`s,
> `read_data`/`write_data`) is *identical* for disk and RAM — only the
> *backing store* differs (an image file vs. a `vector<u8>` per file). The
> cost is the `if (in_ram)` branches scattered through the data accessors;
> the benefit is that a `/tmp` file and a `/etc` file are *the same
> object*, with the same inodes and the same `DirEnt`s — and a test can
> `stat` a `/tmp` file and a `/etc` file and get the *same* `StatInfo`
> shape. (A real OS's tmpfs is a *separate* filesystem type with its own
> on-disk (or rather, on-RAM) layout; here, "one format, two backends" is
> the simpler, more testable choice.)

## The `stat` and `getcwd` / `chdir`

`stat` (the `sc_stat` syscall) reports a file's metadata: it `resolve`s the
path and copies a `StatInfo` (ino, mode, size, links, atime, mtime, type)
to user memory. `getcwd` (the `sc_getcwd`) *reconstructs* the path of the
task's `cwd` inode by walking *up* the tree (the `path_of` function: from
the `cwd` inode, read its `..` to find the parent, find its name in the
parent, and repeat to the root, then join). `chdir` (the `sc_chdir`)
`resolve`s the target and sets the task's `cwd` (and `cwd_in_tmp`) to it.
(`getcwd` is the *inverse* of `resolve` — `resolve` walks *down* from the
root; `path_of` walks *up* from the cwd. Both use the `DirEnt`s.)

> **Run it.** The filesystem is the *feel* of the OS. Boot, and:
>
> ```
> mini-os:/$ ls /
> bin  dev  etc  tmp  www
> mini-os:/$ ls /bin
> cat  echo  httpd  ls  ping  sh  ...  (the MPB1 stubs, Chapter 12)
> mini-os:/$ cat /etc/hosts
> localhost 127.0.0.1
> remote 192.168.1.2
> mini-os 192.168.1.1
> mini-os:/$ echo hello > /tmp/f.txt
> mini-os:/$ cat /tmp/f.txt
> hello
> mini-os:/$ echo second >> /tmp/f.txt
> mini-os:/$ cat /tmp/f.txt
> hello
> second
> ```
>
> (`/etc/hosts` is a *rootfs* file (disk); `/tmp/f.txt` is a *tmpfs* file
> (RAM). The `>>` is the `O_APPEND` (Chapter 6/14) — "second" goes to the
> *end*, not offset 0. Power off and reboot: `/etc/hosts` is *still there*
> (disk); `/tmp/f.txt` is *gone* (RAM). That is the *difference* between
> the two filesystems, visible in one reboot.)

> **Your move.**
> 1. A file is 7000 bytes. How many direct blocks does it use, and does it
>    use the indirect block? (`7000 / 1024 = 6.8`, so 7 blocks. The 6
>    direct blocks hold blocks 0..5 (6 KB); block 6 (the 7th, 976 bytes) is
>    in the *indirect* table (`tbl[0]`). So: 6 direct blocks + 1 indirect
>    block (holding `tbl[0]`) + the data block `tbl[0]` points at = 6 + 1
>    (indirect) + 1 (data) = 8 blocks total.)
> 2. `mkdir a`, `cd a`, `cd ..`, `pwd`. Walk the `cwd` changes: after
>    `mkdir a`, what is the new directory's `..`? After `cd a`, what is
>    `cwd`? After `cd ..`, what is `cwd` (and how does `path_of` know the
>    name)? (The new dir's `..` → the parent's inode. `cd a` sets `cwd` to
>    `a`'s inode. `cd ..` reads `a`'s `..` entry → the parent's inode, and
>    sets `cwd` to it. `path_of` from the parent: walk up via `..` to the
>    root, collecting names, and join.)
> 3. `rm /etc/hosts` — why is that *allowed* (it's a regular file, not a
>    directory)? What about `rmdir /etc` (it's not empty)? Walk `unlink`
>    and `rmdir`: which checks fail for each? (`unlink /etc/hosts`: it's a
>    regular file (type 1), not the root (ino != 1) — allowed, it frees the
>    file's blocks + entry + inode. `rmdir /etc`: it's a directory (type 2),
>    but it's *not empty* (it has `hosts` and `hostname` — `children.size()
>    > 2`) → `-E_EXIST` ("not empty"). So you must `rm /etc/hosts` and
>    `rm /etc/hostname` *first*, then `rmdir /etc`.)

Next: [Chapter 16 — The shell](ch16-the-shell.html).
