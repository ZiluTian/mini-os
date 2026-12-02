// fs_test.cpp - the Unix-style filesystem: inodes, directories, path
// resolution, rename/unlink, and on-disk persistence. Drives UnixFs directly
// (no boot) for the fast unit tests, and one full format/write/read/reopen.
#include "test.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>

// helper: build a fresh in-RAM fs
static UnixFs* make_ram_fs() {
    UnixFs* fs = new UnixFs(true);
    if (fs->format("ram") != 0) { delete fs; return nullptr; }
    return fs;
}

// collect the names in a directory
static std::set<std::string> dir_names(UnixFs* fs, u32 ino) {
    std::set<std::string> names;
    std::vector<DirEnt> ents;
    if (fs->readdir(fs->ino(ino), ents) == 0)
        for (auto& e : ents) names.insert(e.name);
    return names;
}

// ---------------------------------------------------------------------------
TEST(fs_mkdir_create_write_read) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs != nullptr);

    u32 bin = 0;
    T_EQ(fs->mkdir_in(1, "bin", &bin), 0);
    T_OK(bin > 1);
    T_EQ((int)fs->ino(bin)->type, 2);              // directory

    u32 f = 0;
    T_EQ(fs->create_in(bin, "hello", &f), 0);
    T_OK(f > 1);
    T_EQ((int)fs->ino(f)->type, 1);                // regular file

    const char* msg = "hello, mini-os";
    T_EQ(fs->write_data(fs->ino(f), 0, (const u8*)msg, (u32)strlen(msg)), (s64)strlen(msg));
    T_EQ((s64)fs->ino(f)->size, (s64)strlen(msg));

    char buf[64] = {0};
    T_EQ(fs->read_data(fs->ino(f), 0, (u8*)buf, sizeof buf), (s64)strlen(msg));
    T_OK(std::string(buf) == msg);

    delete fs;
}

// ---------------------------------------------------------------------------
TEST(fs_path_resolution) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs);

    u32 bin = 0, binprog = 0;
    T_EQ(fs->mkdir_in(1, "bin", &bin), 0);
    T_EQ(fs->create_in(bin, "sh", &binprog), 0);

    Inode* ino = nullptr;
    std::string last;
    // absolute path from root
    T_EQ(fs->resolve(1, "/bin/sh", &ino, &last), 0);
    T_OK(ino == fs->ino(binprog));
    // relative path with a '.' segment
    T_EQ(fs->resolve(bin, "./sh", &ino, &last), 0);
    T_OK(ino == fs->ino(binprog));
    // '..' climbs out of /bin back to root, then descends again
    Inode* back = nullptr;
    T_EQ(fs->resolve(bin, "../bin", &back, &last), 0);
    T_OK(back == fs->ino(bin));
    // missing final element: *out is null and the name is reported
    Inode* miss = (Inode*)1;                        // sentinel: was it written?
    T_EQ(fs->resolve(1, "/nope", &miss, &last), 0);
    T_OK(miss == nullptr);
    T_OK(last == "nope");

    delete fs;
}

// ---------------------------------------------------------------------------
TEST(fs_readdir_lists_entries) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs);
    u32 d = 0;
    T_EQ(fs->mkdir_in(1, "d", &d), 0);
    T_EQ(fs->create_in(d, "a", nullptr), 0);
    T_EQ(fs->create_in(d, "b", nullptr), 0);

    auto names = dir_names(fs, d);
    T_OK(names.count("a") == 1);
    T_OK(names.count("b") == 1);
    T_OK(names.count(".") == 1);
    T_OK(names.count("..") == 1);
    T_EQ((s64)names.size(), 4);

    delete fs;
}

// ---------------------------------------------------------------------------
TEST(fs_rename_and_unlink) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs);
    u32 f = 0;
    T_EQ(fs->create_in(1, "old", &f), 0);
    T_EQ(fs->rename(1, "old", "new"), 0);

    Inode* ino = nullptr;
    std::string last;
    T_EQ(fs->resolve(1, "/new", &ino, &last), 0);
    T_OK(ino == fs->ino(f));
    Inode* gone = (Inode*)1;
    T_EQ(fs->resolve(1, "/old", &gone, &last), 0);   // old name is gone
    T_OK(gone == nullptr);

    T_EQ(fs->unlink(1, "new"), 0);
    T_EQ(fs->resolve(1, "/new", &gone, &last), 0);
    T_OK(gone == nullptr);                            // deleted

    delete fs;
}

// ---------------------------------------------------------------------------
TEST(fs_rmdir_empty_and_nonempty) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs);
    u32 d = 0;
    T_EQ(fs->mkdir_in(1, "empty", &d), 0);
    T_EQ(fs->rmdir(1, "empty"), 0);                        // empty -> ok

    u32 full = 0;
    T_EQ(fs->mkdir_in(1, "full", &full), 0);
    T_EQ(fs->create_in(full, "x", nullptr), 0);
    T_EQ(fs->rmdir(1, "full"), -E_EXIST);                  // not empty -> refuse

    // unlink of a directory is refused
    T_EQ(fs->unlink(1, "full"), -E_ISDIR);

    delete fs;
}

// ---------------------------------------------------------------------------
// writes past the 6 direct blocks (6 KB) exercise the one-level indirection
// ---------------------------------------------------------------------------
TEST(fs_large_file_direct_and_indirect) {
    UnixFs* fs = make_ram_fs();
    T_OK(fs);
    u32 f = 0;
    T_EQ(fs->create_in(1, "big", &f), 0);

    const u32 n = 8192;                                     // 8 KB > 6 KB direct
    std::vector<u8> src(n), dst(n, 0);
    for (u32 i = 0; i < n; i++) src[i] = (u8)(i * 7);
    T_EQ(fs->write_data(fs->ino(f), 0, src.data(), n), (s64)n);
    T_EQ((s64)fs->ino(f)->size, (s64)n);

    T_EQ(fs->read_data(fs->ino(f), 0, dst.data(), n), (s64)n);
    T_OK(dst == src);

    // a mid-file read that straddles the direct/indirect boundary
    std::vector<u8> tail(1024, 0);
    T_EQ(fs->read_data(fs->ino(f), 6000, tail.data(), 1024), (s64)1024);
    for (u32 i = 0; i < 1024; i++)
        T_OK(tail[i] == src[6000 + i]);

    delete fs;
}

// ---------------------------------------------------------------------------
// full disk round-trip: format -> write -> flush -> reopen -> read back
// ---------------------------------------------------------------------------
TEST(fs_disk_persistence_roundtrip) {
    // CWD-independent: the image lives in the temp dir, unique per process
    std::error_code ec;
    std::string path = (std::filesystem::temp_directory_path(ec) /
                        ("mini-os-testfs-" + std::to_string((uintptr_t)&path) + ".img"))
                           .string();
    {
        UnixFs fs(false);
        T_EQ(fs.format(path), 0);
        u32 d = 0;
        T_EQ(fs.mkdir_in(1, "data", &d), 0);
        u32 f = 0;
        T_EQ(fs.create_in(d, "blob", &f), 0);
        const char* payload = "persist me across a reboot";
        T_EQ(fs.write_data(fs.ino(f), 0, (const u8*)payload, (u32)strlen(payload)),
             (s64)strlen(payload));
        fs.flush();
    }
    // reopen and verify the bytes survived
    {
        UnixFs fs(false);
        T_EQ(fs.open_image(path), 0);
        Inode* ino = nullptr;
        std::string last;
        T_EQ(fs.resolve(1, "/data/blob", &ino, &last), 0);
        T_OK(ino != nullptr);
        char buf[64] = {0};
        T_EQ(fs.read_data(ino, 0, (u8*)buf, sizeof buf), (s64)strlen("persist me across a reboot"));
        T_OK(std::string(buf) == "persist me across a reboot");
    }
    std::remove(path.c_str());
}

// ---------------------------------------------------------------------------
// the booted kernel seeds a usable std tree on a fresh disk
// ---------------------------------------------------------------------------
TEST(fs_booted_std_tree) {
    Booted b({ "ls /", "cat /etc/hosts", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "bin/");
    T_HAS(b.out(), "etc/");
    T_HAS(b.out(), "dev/");
    T_HAS(b.out(), "www/");
    T_HAS(b.out(), "localhost 127.0.0.1");
}

// ---------------------------------------------------------------------------
// shell '>>' (O_APPEND): the second write appends, it does not clobber
// ---------------------------------------------------------------------------
TEST(fs_shell_append_redirect) {
    Booted b({ "echo one > /tmp/a.txt",
               "echo two >> /tmp/a.txt",
               "cat /tmp/a.txt", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "one\ntwo\n");
    T_EQ((s64)b.k->live_tasks(), 0);
}
