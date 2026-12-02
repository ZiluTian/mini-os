// main.cpp - host entry point of mini-os.
//
//   mini-os                 interactive shell on the host terminal
//   mini-os --script FILE   feed a command script to the shell (typed-in)
//   mini-os mkfs [PATH]     format a disk image and exit
#include "kernel.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

static void usage(const char* prog) {
    std::printf("mini-os - a tiny C++20 operating system (simulated on the host)\n\n");
    std::printf("usage:\n");
    std::printf("  %s [options]          boot and run the shell\n", prog);
    std::printf("  %s mkfs [PATH]        format a disk image (default disk/disk.img)\n", prog);
    std::printf("\noptions:\n");
    std::printf("  --disk PATH           disk image path (default: disk/disk.img)\n");
    std::printf("  --script FILE         feed commands to the shell from FILE, one per line\n");
    std::printf("  --ticks N             watchdog: power off after N ticks (0 = off)\n");
    std::printf("  --quiet               suppress the boot banner and shutdown chatter\n");
    std::printf("  -h, --help            this help\n");
}

static int cmd_mkfs(int argc, char** argv) {
    std::string path = (argc > 2) ? argv[2] : "disk/disk.img";
    UnixFs fs(false);
    if (fs.format(path) != 0) {
        std::printf("mkfs: failed to format %s\n", path.c_str());
        return 1;
    }
    std::printf("mkfs: formatted %s (%u KB, superblock %c%c%c%c)\n",
                path.c_str(), FS_BLOCKS * FS_BS / 1024,
                (char)(FS_MAGIC & 0xFF), (char)((FS_MAGIC >> 8) & 0xFF),
                (char)((FS_MAGIC >> 16) & 0xFF), (char)((FS_MAGIC >> 24) & 0xFF));
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "mkfs") == 0)
        return cmd_mkfs(argc, argv);

    Kernel::Options opt;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--disk" && i + 1 < argc)        opt.disk_path = argv[++i];
        else if (a == "--script" && i + 1 < argc) opt.input_file = argv[++i];
        else if (a == "--ticks" && i + 1 < argc)  opt.max_ticks = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--quiet")                  opt.quiet = true;
        else if (a == "-h" || a == "--help")      { usage(argv[0]); return 0; }
        else {
            std::printf("mini-os: unknown option '%s'\n\n", a.c_str());
            usage(argv[0]);
            return 1;
        }
    }

    Kernel k(opt);
    if (k.boot() != 0) return 1;
    k.run();
    return 0;
}
