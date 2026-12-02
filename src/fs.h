// fs.h - VFS: File objects, inodes, the Unix-style on-disk filesystem
// (superblock, inode table, bitmaps, directories) and a RAM-backed variant.
#pragma once
#include "types.h"
#include <string>
#include <vector>
#include <map>

// ---------------------------------------------------------------------------
// on-disk structures (binary-packed, little-endian)
// ---------------------------------------------------------------------------
constexpr u32 FS_BS = 1024;             // block size
constexpr u32 FS_BLOCKS = 8192;         // 8 MB image
constexpr int FS_NINODES = 128;
constexpr u32 FS_MAGIC = 0x4D494E46;    // "MINF"

struct SuperBlock {
    u32 magic;
    u32 nblocks;
    u32 bs;
    u32 ninodes;
    u32 ibitmap_block;
    u32 bbitmap_block;
    u32 ino_table0;
    u32 root;
    u32 free_inodes;
    u32 free_blocks;
    u32 created;
};

struct Inode {
    u32 mode;      // 0x4000 dir | 0x8000 dev, + rw bits
    u32 size;      // bytes (for regular files)
    u32 links;
    u32 atime;
    u32 mtime;
    u32 type;      // 1 reg, 2 dir, 3 dev
    u32 data[6];   // direct block pointers
    u32 indirect;  // one-level indirection (256 block numbers)
    u32 dev;       // device id for type 3
    u32 pad[2];    // reserved
};
static_assert(sizeof(Inode) == 64, "Inode must be 64 bytes");
constexpr int INO_PER_BLOCK = FS_BS / 64;      // 16

struct DirEnt {
    u32 ino;
    char name[28];
};
static_assert(sizeof(DirEnt) == 32, "DirEnt must be 32 bytes");

struct StatInfo {
    u32 ino, mode, size, links, atime, mtime, type;
};

// open-file flags
constexpr int O_RDONLY = 0x01, O_WRONLY = 0x02, O_RDWR = 0x03,
             O_CREAT  = 0x100, O_TRUNC  = 0x200, O_APPEND = 0x400;

// ---------------------------------------------------------------------------
// File: a VFS open-file object (ref-counted, shared across fork/dup)
// ---------------------------------------------------------------------------
struct Task;
struct File {
    // vtable: read returns bytes read, or FILE_BLOCK (-1000) to block the caller
    struct VOps {
        s64 (*read)(File*, Task*, u8*, u32);
        s64 (*write)(File*, Task*, const u8*, u32);
        s64 (*lseek)(File*, s64, int);
        void (*close)(File*);
    };
    static constexpr s64 FILE_BLOCK = -1000;

    const VOps* vops;
    void* fs;         // UnixFs* for filesystem files
    void* dev;        // Device* for device files
    Inode* ino;       // filesystem files
    u32 off = 0;
    int flags = O_RDONLY;
    int refcnt = 0;
    u32 extra = 0;    // driver-private (pipes: 0 = read end, 1 = write end)
};

// ---------------------------------------------------------------------------
// Device: kernel device driver interface (/dev/*)
// ---------------------------------------------------------------------------
struct Device {
    u32 dev_id;
    virtual ~Device() = default;
    virtual s64 read(File* f, Task* t, u8* buf, u32 n) { (void)f; (void)t; (void)buf; (void)n; return -E_IO; }
    virtual s64 write(File* f, Task* t, const u8* buf, u32 n) { (void)f; (void)t; (void)buf; return (s64)n; }
    virtual void close(File* f) { (void)f; }
};

// ---------------------------------------------------------------------------
// UnixFs: the Unix-style filesystem, backed by a disk image (or RAM for tmpfs)
// layout: b0 superblock | b1 inode bitmap | b2 block bitmap |
//         b3.. ino_table0+n inode table | data...
// ---------------------------------------------------------------------------
class UnixFs {
public:
    explicit UnixFs(bool in_ram) : in_ram(in_ram) {}

    int  format(const std::string& path);      // create a fresh filesystem image
    int  open_image(const std::string& path);  // load an existing image
    void flush();                              // write back dirty image
    void close();

    Inode* ino(u32 i) { return &ino_arr[i]; }
    u32    ino_index(const Inode* in) const { return (u32)(in - ino_arr); }
    u32    new_inode();                          // 0 on OOM
    bool   free_inode(u32 i);
    u32    new_block();                          // 0 on OOM
    void   free_block(u32 b);

    // data-block access for inode data block index bi (0-based)
    int    get_block(Inode* in, u32 bi, bool alloc);   // block number or 0
    int    set_block(Inode* in, u32 bi, u32 blockno);  // 0 removes
    u8*    block_ptr(u32 b);                     // host pointer to a data block

    // path handling (paths are '/', '.' and '..' aware)
    int    resolve(u32 cwd, const char* path, Inode** out, std::string* last_name_out);
    int    resolve_parent(u32 cwd, const char* path, Inode** parent_out, std::string* last_name_out);
    std::string path_of(u32 ino_num);

    int    mkdir_in(u32 parent_ino, const char* name, u32* new_ino);
    int    create_in(u32 parent_ino, const char* name, u32* new_ino);
    int    open_file(u32 cwd, const char* path, int flags, Inode** ino_out);
    int    unlink(u32 cwd, const char* path);
    int    rmdir(u32 cwd, const char* path);
    int    rename(u32 cwd, const char* oldp, const char* newp);
    int    readdir(Inode* dir, std::vector<DirEnt>& out);
    s64    read_data(Inode* in, u32 off, u8* dst, u32 n);
    s64    write_data(Inode* in, u32 off, const u8* src, u32 n);
    void   truncate(Inode* in, u32 size);

    bool   is_ram() const { return in_ram; }
    u32    free_blocks() const { return sb.free_blocks; }

private:
    bool in_ram;
    std::string img_path;
    std::vector<u8> img;                 // full image in RAM, flushed on close/flush
    SuperBlock sb{};
    Inode ino_arr[FS_NINODES];
    std::vector<bool> ino_used;
    std::vector<bool> blk_used;
    std::map<u32, std::vector<u8>> ram_data;   // tmpfs file data (ino -> bytes)

    void save_meta();
    int  load_dir(Inode* dir, std::vector<DirEnt>& out);
    int  dir_add(Inode* dir, const char* name, u32 ino);
    int  dir_del(Inode* dir, const char* name);
    void sync_ino(u32 i);
    u32  new_block_nosync();
};

// global "current tick" seam (set by the Kernel; used by fs for atime/mtime)
u64 minos_now_tick();

// helpers shared with the kernel
int  fs_mkdev_inode(UnixFs* fs, u32 parent_ino, const char* name, u32 dev_id);
u32  fs_ino_of_dev(UnixFs* fs, u32 dev_id);
