// fs.cpp - VFS vtables, device drivers (console, null, pipes) and the
// Unix-style filesystem (superblock, inodes, bitmaps, directories).
#include "kernel.h"
#include <cstdio>
#include <cstring>
#include <algorithm>

u64* g_minos_tick_ptr = nullptr;
u64 minos_now_tick() { return g_minos_tick_ptr ? *g_minos_tick_ptr : 0; }

// ===========================================================================
// VFS vtables
// ===========================================================================
static s64 fs_read_vop(File* f, Task* t, u8* buf, u32 n) {
    (void)t;
    UnixFs* fs = (UnixFs*)f->fs;
    s64 r = fs->read_data(f->ino, f->off, buf, n);
    if (r > 0) f->off += (u32)r;
    return r;
}
static s64 fs_write_vop(File* f, Task*, const u8* buf, u32 n) {
    if (!(f->flags & O_WRONLY) && !(f->flags & O_RDWR)) return -E_ACCES;
    UnixFs* fs = (UnixFs*)f->fs;
    if (f->flags & O_APPEND) f->off = f->ino->size;
    s64 r = fs->write_data(f->ino, f->off, buf, n);
    if (r > 0) f->off += (u32)r;
    return r;
}
static s64 fs_lseek_vop(File* f, s64 off, int whence) {
    u32 base = (whence == 0) ? 0 : (whence == 1) ? f->off : f->ino->size;
    s64 n = (s64)base + off;
    if (n < 0) return -E_ACCES;
    f->off = (u32)n;
    return (s64)f->off;
}
const File::VOps FS_VOPS = { fs_read_vop, fs_write_vop, fs_lseek_vop, nullptr };

static s64 dev_read_vop(File* f, Task* t, u8* buf, u32 n) {
    return ((Device*)f->dev)->read(f, t, buf, n);
}
static s64 dev_write_vop(File* f, Task* t, const u8* buf, u32 n) {
    return ((Device*)f->dev)->write(f, t, buf, n);
}
static s64 dev_lseek_vop(File* f, s64, int) { return (s64)f->off; }
static void dev_close_vop(File* f) { ((Device*)f->dev)->close(f); }
const File::VOps DEV_VOPS = { dev_read_vop, dev_write_vop, dev_lseek_vop, dev_close_vop };

// ===========================================================================
// /dev/null
// ===========================================================================
struct NullDevice : Device {
    NullDevice() { dev_id = 2; }
    s64 read(File*, Task*, u8*, u32) override { return 0; }
    s64 write(File*, Task*, const u8*, u32 n) override { return (s64)n; }
};
static NullDevice g_nulldev;

Device* Kernel::device(u32 id) {
    switch (id) {
        case 1: return &console;
        case 2: return &g_nulldev;
        default: return nullptr;
    }
}

// ===========================================================================
// Console device
// ===========================================================================
s64 ConsoleDev::read(File* f, Task* t, u8* buf, u32 n) {
    if (in.empty()) {
        if (eof) return 0;
        rd_wait = t;
        t->blk_file = f;              // so wake_task can re-run this read
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_CONSOLE;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    u32 cnt = n;
    while (cnt && !in.empty()) { *buf++ = in.front(); in.pop_front(); cnt--; }
    return (s64)(n - cnt);
}

s64 ConsoleDev::write(File*, Task*, const u8* buf, u32 n) {
    if (k) k->kprint(std::string((const char*)buf, n));
    return (s64)n;
}

void ConsoleDev::close(File*) {}

void ConsoleDev::key(const std::string& bytes) {
    for (char c : bytes) in.push_back((u8)c);
    if (rd_wait && rd_wait->state == TASK_BLOCKED) {
        rd_wait->k->wake_task(rd_wait);   // re-runs the blocked read
        rd_wait = nullptr;
    }
}

void ConsoleDev::mark_eof() {
    eof = true;
    if (rd_wait && rd_wait->state == TASK_BLOCKED) {
        rd_wait->k->wake_task(rd_wait);
        rd_wait = nullptr;
    }
}

// ===========================================================================
// Pipe device
// ===========================================================================
PipeDev* Kernel::make_pipe() { return new PipeDev(); }

s64 PipeDev::read(File* f, Task* t, u8* dst, u32 n) {
    if (wr_closed && buf.empty()) return 0;                    // EOF
    if (buf.empty()) {
        rd_wait = t;
        t->blk_file = f;              // so wake_task can re-run this read
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_PIPE_RD;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    u32 cnt = std::min(n, (u32)buf.size());
    memcpy(dst, buf.data(), cnt);
    buf.erase(buf.begin(), buf.begin() + cnt);
    if (wr_wait && wr_wait->state == TASK_BLOCKED) {
        wr_wait->k->wake_task(wr_wait);   // space freed: writer re-runs
        wr_wait = nullptr;
    }
    return (s64)cnt;
}

s64 PipeDev::write(File* f, Task* t, const u8* data, u32 n) {
    if (wr_closed) return 0;
    if (rd_closed) {
        t->pending_sig.push_back(SIGPIPE);
        return -E_PIPE;
    }
    if (buf.size() + n > CAP) {
        wr_wait = t;
        t->blk_file = f;              // so wake_task can re-run this write
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_PIPE_WR;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    buf.insert(buf.end(), data, data + n);
    if (rd_wait && rd_wait->state == TASK_BLOCKED) {
        rd_wait->k->wake_task(rd_wait);
        rd_wait = nullptr;
    }
    return (s64)n;
}

void PipeDev::close(File* f) {
    // The vop runs on EVERY close of a reference; the end only "dies" when
    // this is the last reference (sc_close decrements refcnt right after).
    if (f->refcnt != 1) return;
    if (f->extra == 0) {
        rd_closed = true;
        if (wr_wait && wr_wait->state == TASK_BLOCKED) {
            wr_wait->k->wake_task(wr_wait);   // writer re-runs: gets E_PIPE
            wr_wait = nullptr;
        }
    } else {
        wr_closed = true;
        if (rd_wait && rd_wait->state == TASK_BLOCKED) {
            rd_wait->k->wake_task(rd_wait);   // reader re-runs: drains/EOF
            rd_wait = nullptr;
        }
    }
}

// ===========================================================================
// UnixFs
//
// The RAM variant (tmpfs) lays file data out contiguously from offset 0 in
// ram_data[ino], padded to the block boundary; the on-disk variant maps data
// block index k to physical block in->data[k] (or the indirect table).
// ===========================================================================
static inline size_t ram_pad(u32 bytes) {
    return (size_t)((bytes + FS_BS - 1) / FS_BS) * FS_BS;
}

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
    u8* p;
    if (in_ram) {
        auto& d = ram_data[1];
        d.assign(ram_pad(r->size), 0);
        p = d.data();
    } else {
        p = img.data() + (size_t)b * FS_BS;
    }
    DirEnt* e = (DirEnt*)p;
    e[0].ino = 1; strcpy(e[0].name, ".");
    e[1].ino = 1; strcpy(e[1].name, "..");
    save_meta();
    return 0;
}

int UnixFs::open_image(const std::string& path) {
    if (path.empty() || path == "ram") return format(path);
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return -E_NOENT;
    std::vector<u8> raw((size_t)FS_BLOCKS * FS_BS, 0);
    size_t got = std::fread(raw.data(), 1, raw.size(), fp);
    std::fclose(fp);
    if (got != raw.size()) return -E_IO;

    SuperBlock sb0;
    memcpy(&sb0, raw.data(), sizeof sb0);
    if (sb0.magic != FS_MAGIC) return -E_NOENT;
    sb = sb0;

    in_ram = false;
    img_path = path;
    this->img = std::move(raw);

    ino_used.assign(FS_NINODES, false);
    blk_used.assign(FS_BLOCKS, false);
    const u8* ib = img.data() + (size_t)sb.ibitmap_block * FS_BS;
    for (u32 i = 0; i < FS_NINODES; i++)
        ino_used[i] = (ib[i >> 3] >> (i & 7)) & 1;
    const u8* bb = img.data() + (size_t)sb.bbitmap_block * FS_BS;
    for (u32 b = 0; b < FS_BLOCKS; b++)
        blk_used[b] = (bb[b >> 3] >> (b & 7)) & 1;

    for (u32 i = 0; i < FS_NINODES; i++)
        memcpy(&ino_arr[i],
               img.data() + (size_t)(sb.ino_table0 + i / INO_PER_BLOCK) * FS_BS
               + (size_t)(i % INO_PER_BLOCK) * 64, 64);
    return 0;
}

void UnixFs::flush() {
    if (in_ram) return;
    save_meta();
    std::FILE* fp = std::fopen(img_path.c_str(), "wb");
    if (fp) { std::fwrite(img.data(), 1, img.size(), fp); std::fclose(fp); }
}

void UnixFs::close() { flush(); }

void UnixFs::save_meta() {
    if (in_ram) return;
    memcpy(img.data(), &sb, sizeof sb);
    u8* ib = img.data() + (size_t)sb.ibitmap_block * FS_BS;
    memset(ib, 0, (FS_NINODES + 7) / 8);
    for (u32 i = 0; i < FS_NINODES; i++)
        if (ino_used[i]) ib[i >> 3] |= (u8)(1 << (i & 7));
    u8* bb = img.data() + (size_t)sb.bbitmap_block * FS_BS;
    memset(bb, 0, FS_BLOCKS / 8);
    for (u32 b = 0; b < FS_BLOCKS; b++)
        if (blk_used[b]) bb[b >> 3] |= (u8)(1 << (b & 7));
    for (u32 i = 0; i < FS_NINODES; i++)
        memcpy(img.data() + (size_t)(sb.ino_table0 + i / INO_PER_BLOCK) * FS_BS
               + (size_t)(i % INO_PER_BLOCK) * 64, &ino_arr[i], 64);
}

void UnixFs::sync_ino(u32 i) {
    if (in_ram) return;
    memcpy(img.data() + (size_t)(sb.ino_table0 + i / INO_PER_BLOCK) * FS_BS
           + (size_t)(i % INO_PER_BLOCK) * 64, &ino_arr[i], 64);
}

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

bool UnixFs::free_inode(u32 i) {
    if (i == 0 || !ino_used[i]) return false;
    ino_used[i] = false;
    ino_arr[i] = Inode{};
    sb.free_inodes++;
    save_meta();
    return true;
}

u32 UnixFs::new_block() {
    u32 b = new_block_nosync();
    if (b) save_meta();
    return b;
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

void UnixFs::free_block(u32 b) {
    if (b == 0 || !blk_used[b]) return;
    blk_used[b] = false;
    sb.free_blocks++;
    save_meta();
}

u8* UnixFs::block_ptr(u32 b) { return img.data() + (size_t)b * FS_BS; }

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

int UnixFs::set_block(Inode* in, u32 bi, u32 b) {
    u32 ino_num = (u32)(in - ino_arr);
    if (bi < 6) {
        in->data[bi] = b;
        sync_ino(ino_num);
    } else if (in->indirect) {
        u32* tbl = (u32*)(img.data() + (size_t)in->indirect * FS_BS);
        tbl[bi - 6] = b;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// data access
// ---------------------------------------------------------------------------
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
    u32 cur = off, done = 0;
    while (n) {
        u32 b = cur / FS_BS, offb = cur % FS_BS;
        u32 cnt = std::min<u32>(n, FS_BS - offb);
        cnt = std::min(cnt, end - b * FS_BS);
        if (in_ram) {
            auto& d = ram_data[ino_num];
            memcpy(d.data() + (size_t)b * FS_BS + offb, src, cnt);
        } else {
            u32 blk = get_block(in, b, true);
            if (!blk) break;
            memcpy(block_ptr(blk) + offb, src, cnt);
        }
        src += cnt; cur += cnt; n -= cnt; done += cnt;
    }
    return (s64)done;
}

void UnixFs::truncate(Inode* in, u32 size) {
    if (size >= in->size) return;
    u32 ino_num = (u32)(in - ino_arr);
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
    if (in_ram) {
        auto it = ram_data.find(ino_num);
        if (it != ram_data.end()) it->second.resize(ram_pad(size), 0);
    }
    in->size = size;
    sync_ino(ino_num);
}

// ---------------------------------------------------------------------------
// directories & paths
// ---------------------------------------------------------------------------
int UnixFs::load_dir(Inode* dir, std::vector<DirEnt>& out) {
    if (dir->type != 2) return -E_NOTDIR;
    u32 ino_num = (u32)(dir - ino_arr);
    out.clear();
    u32 nblocks = (dir->size + FS_BS - 1) / FS_BS;
    for (u32 b = 0; b < nblocks; b++) {
        const u8* p;
        if (in_ram) {
            auto it = ram_data.find(ino_num);
            if (it == ram_data.end() || it->second.size() < (size_t)(b + 1) * FS_BS) break;
            p = it->second.data() + (size_t)b * FS_BS;
        } else {
            u32 blk = get_block(dir, b, false);
            if (!blk) break;
            p = block_ptr(blk);
        }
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

int UnixFs::dir_add(Inode* dir, const char* name, u32 ino) {
    u32 ino_num = (u32)(dir - ino_arr);
    if (strlen(name) >= 28) return -E_NOENT;
    u32 need = dir->size + 32;
    u32 nblocks = (need + FS_BS - 1) / FS_BS;
    for (u32 b = dir->size / FS_BS; b < nblocks; b++) {
        if (!in_ram && get_block(dir, b, true) == 0) return -E_NOSPC;
        if (in_ram) {
            auto& d = ram_data[ino_num];
            if (d.size() < ram_pad(need)) d.resize(ram_pad(need), 0);
        }
    }
    dir->size = need;
    u32 b = (need - 32) / FS_BS, off = (need - 32) % FS_BS;
    u8* p;
    if (in_ram) p = ram_data[ino_num].data() + (size_t)b * FS_BS + off;
    else p = block_ptr(get_block(dir, b, true)) + off;
    DirEnt e;
    e.ino = ino;
    strcpy(e.name, name);
    memcpy(p, &e, 32);
    sync_ino(ino_num);
    return 0;
}

int UnixFs::dir_del(Inode* dir, const char* name) {
    u32 ino_num = (u32)(dir - ino_arr);
    std::vector<DirEnt> ents;
    load_dir(dir, ents);
    int idx = -1;
    for (int i = 0; i < (int)ents.size(); i++)
        if (strcmp(ents[i].name, name) == 0) { idx = i; break; }
    if (idx < 0) return -E_NOENT;
    u32 total = dir->size;
    for (u32 off = (u32)idx * 32; off + 32 < total; off += 32) {
        u32 bd = off / FS_BS, od = off % FS_BS;
        u32 bs = (off + 32) / FS_BS, os = (off + 32) % FS_BS;
        u8* dstp, *srcp;
        if (in_ram) {
            dstp = ram_data[ino_num].data() + (size_t)bd * FS_BS + od;
            srcp = ram_data[ino_num].data() + (size_t)bs * FS_BS + os;
        } else {
            dstp = block_ptr(get_block(dir, bd, false)) + od;
            srcp = block_ptr(get_block(dir, bs, false)) + os;
        }
        memcpy(dstp, srcp, 32);
    }
    dir->size = total - 32;
    u32 nb = (dir->size + FS_BS - 1) / FS_BS;
    for (u32 b = nb; b < 6; b++)
        if (dir->data[b]) { free_block(dir->data[b]); dir->data[b] = 0; }
    if (in_ram) {
        auto it = ram_data.find(ino_num);
        if (it != ram_data.end()) it->second.resize(ram_pad(dir->size), 0);
    }
    sync_ino(ino_num);
    return 0;
}

static void split_path(const char* path, bool* abs, std::vector<std::string>& parts) {
    std::string s(path);
    *abs = (!s.empty() && s[0] == '/');
    size_t start = *abs ? 1 : 0;
    for (size_t i = start; i <= s.size(); i++) {
        if (i == s.size() || s[i] == '/') {
            if (i > start) parts.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
}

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

int UnixFs::resolve_parent(u32 cwd, const char* path, Inode** parent_out, std::string* last_name_out) {
    bool abs;
    std::vector<std::string> parts;
    split_path(path, &abs, parts);
    if (parts.empty()) return -E_NOENT;
    u32 cur = abs ? 1 : cwd;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        const char* nm = parts[i].c_str();
        if (strcmp(nm, ".") == 0) continue;
        if (strcmp(nm, "..") == 0) {
            std::vector<DirEnt> ents;
            load_dir(&ino_arr[cur], ents);
            for (auto& e : ents) if (strcmp(e.name, "..") == 0) cur = e.ino;
            continue;
        }
        std::vector<DirEnt> ents;
        int r = load_dir(&ino_arr[cur], ents);
        if (r) return r;
        u32 found = 0;
        for (auto& e : ents) if (strcmp(e.name, nm) == 0) found = e.ino;
        if (!found) return -E_NOENT;
        cur = found;
        if (ino_arr[cur].type != 2) return -E_NOTDIR;
    }
    *parent_out = &ino_arr[cur];
    if (last_name_out) *last_name_out = parts.back();
    return 0;
}

int UnixFs::mkdir_in(u32 parent_ino, const char* name, u32* new_ino) {
    Inode* parent = &ino_arr[parent_ino];
    if (parent->type != 2) return -E_NOTDIR;
    std::vector<DirEnt> ents;
    load_dir(parent, ents);
    for (auto& e : ents) if (strcmp(e.name, name) == 0) return -E_EXIST;
    u32 ino = new_inode();
    if (!ino) return -E_NOSPC;
    Inode* in = &ino_arr[ino];
    in->type = 2;
    in->links = 2;
    in->mode = 0x40ED;
    in->mtime = (u32)minos_now_tick();
    u32 b = new_block();
    if (!b) { free_inode(ino); return -E_NOSPC; }
    in->data[0] = b;
    in->size = 64;
    DirEnt e0{}, e1{};
    e0.ino = ino; strcpy(e0.name, ".");
    e1.ino = parent_ino; strcpy(e1.name, "..");
    u8* p;
    if (in_ram) {
        auto& d = ram_data[ino];
        d.assign(ram_pad(in->size), 0);
        p = d.data();
    } else {
        p = block_ptr(b);
    }
    memcpy(p, &e0, 32);
    memcpy(p + 32, &e1, 32);
    if (dir_add(parent, name, ino)) { free_block(b); free_inode(ino); return -E_NOSPC; }
    parent->links++;
    sync_ino(parent_ino);
    if (new_ino) *new_ino = ino;
    return 0;
}

int UnixFs::create_in(u32 parent_ino, const char* name, u32* new_ino) {
    Inode* parent = &ino_arr[parent_ino];
    if (parent->type != 2) return -E_NOTDIR;
    std::vector<DirEnt> ents;
    load_dir(parent, ents);
    for (auto& e : ents) if (strcmp(e.name, name) == 0) return -E_EXIST;
    u32 ino = new_inode();
    if (!ino) return -E_NOSPC;
    Inode* in = &ino_arr[ino];
    in->type = 1;
    in->links = 1;
    in->mode = 0x81A4;
    in->mtime = (u32)minos_now_tick();
    if (dir_add(parent, name, ino)) { free_inode(ino); return -E_NOSPC; }
    if (new_ino) *new_ino = ino;
    return 0;
}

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

int UnixFs::unlink(u32 cwd, const char* path) {
    Inode* parent = nullptr;
    std::string name;
    int r = resolve_parent(cwd, path, &parent, &name);
    if (r) return r;
    std::vector<DirEnt> ents;
    load_dir(parent, ents);
    u32 victim = 0;
    for (auto& e : ents) if (strcmp(e.name, name.c_str()) == 0) victim = e.ino;
    if (!victim) return -E_NOENT;
    if (victim == 1) return -E_PERM;
    Inode* in = &ino_arr[victim];
    if (in->type == 2) return -E_ISDIR;
    for (int i = 0; i < 6; i++) if (in->data[i]) free_block(in->data[i]);
    if (in->indirect) {
        if (!in_ram) {
            u32* tbl = (u32*)(img.data() + (size_t)in->indirect * FS_BS);
            for (int i = 0; i < 256; i++) if (tbl[i]) free_block(tbl[i]);
        }
        free_block(in->indirect);
    }
    if (in_ram) ram_data.erase(victim);
    if (dir_del(parent, name.c_str())) return -E_IO;
    in->links = 0;
    free_inode(victim);
    return 0;
}

int UnixFs::rmdir(u32 cwd, const char* path) {
    Inode* parent = nullptr;
    std::string name;
    int r = resolve_parent(cwd, path, &parent, &name);
    if (r) return r;
    std::vector<DirEnt> ents;
    load_dir(parent, ents);
    u32 victim = 0;
    for (auto& e : ents) if (strcmp(e.name, name.c_str()) == 0) victim = e.ino;
    if (!victim) return -E_NOENT;
    Inode* in = &ino_arr[victim];
    if (in->type != 2) return -ENOTDIR;
    std::vector<DirEnt> children;
    load_dir(in, children);
    if (children.size() > 2) return -E_EXIST;          // not empty
    for (int i = 0; i < 6; i++) if (in->data[i]) free_block(in->data[i]);
    if (in_ram) ram_data.erase(victim);
    if (dir_del(parent, name.c_str())) return -E_IO;
    in->links = 0;
    free_inode(victim);
    return 0;
}

int UnixFs::rename(u32 cwd, const char* oldp, const char* newp) {
    Inode* oldparent = nullptr, *newparent = nullptr;
    std::string oldname, newname;
    int r = resolve_parent(cwd, oldp, &oldparent, &oldname);
    if (r) return r;
    r = resolve_parent(cwd, newp, &newparent, &newname);
    if (r) return r;
    std::vector<DirEnt> ents;
    load_dir(oldparent, ents);
    u32 mover = 0;
    for (auto& e : ents) if (strcmp(e.name, oldname.c_str()) == 0) mover = e.ino;
    if (!mover) return -E_NOENT;
    if (mover == 1) return -E_PERM;
    std::vector<DirEnt> nents;
    load_dir(newparent, nents);
    for (auto& e : nents) if (strcmp(e.name, newname.c_str()) == 0) return -E_EXIST;
    if (dir_del(oldparent, oldname.c_str())) return -E_IO;
    if (dir_add(newparent, newname.c_str(), mover)) return -E_IO;
    if (ino_arr[mover].type == 2) {
        // fix ".." of the moved directory
        dir_del(&ino_arr[mover], "..");
        dir_add(&ino_arr[mover], "..", (u32)(newparent - ino_arr));
    }
    return 0;
}

int UnixFs::readdir(Inode* dir, std::vector<DirEnt>& out) {
    return load_dir(dir, out);
}

std::string UnixFs::path_of(u32 ino_num) {
    std::vector<std::string> names;
    u32 cur = ino_num;
    for (int depth = 0; depth < 32 && cur != 1; depth++) {
        std::vector<DirEnt> ents;
        load_dir(&ino_arr[cur], ents);
        u32 parent = 0;
        for (auto& e : ents) if (strcmp(e.name, "..") == 0) parent = e.ino;
        if (!parent || parent == cur) break;
        std::vector<DirEnt> pent;
        load_dir(&ino_arr[parent], pent);
        bool found = false;
        for (auto& e : pent)
            if (e.ino == cur) { names.push_back(e.name); found = true; }
        if (!found) break;
        cur = parent;
    }
    std::string out = "/";
    for (auto it = names.rbegin(); it != names.rend(); ++it) {
        if (out != "/") out += "/";
        out += *it;
    }
    return out;
}

// ===========================================================================
// helpers
// ===========================================================================
int fs_mkdev_inode(UnixFs* fs, u32 parent_ino, const char* name, u32 dev_id) {
    u32 ino = 0;
    if (fs->create_in(parent_ino, name, &ino) != 0) return -1;
    Inode* in = fs->ino(ino);
    in->type = 3;
    in->dev = dev_id;
    in->links = 1;
    return 0;
}

u32 fs_ino_of_dev(UnixFs* fs, u32 dev_id) {
    for (u32 i = 1; i < FS_NINODES; i++)
        if (fs->ino(i)->type == 3 && fs->ino(i)->dev == dev_id) return i;
    return 0;
}
