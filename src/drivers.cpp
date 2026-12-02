// drivers.cpp - host hardware drivers that feed the simulated machine.
// interactive_keyboard(): in interactive mode (no script), a thread polls
// the host console and injects key IRQs into the kernel.
#include "kernel.h"
#include <chrono>

#ifdef _WIN32
#include <conio.h>
#else
#include <iostream>   // std::cin for the non-Windows fallback below
#endif

void Kernel::interactive_keyboard() {
#ifdef _WIN32
    while (!halted_) {
        if (_kbhit()) {
            int ch = _getch();
            switch (ch) {
                case '\r':   inject_key("\n");   break;  // Enter -> newline
                case 3:      inject_key("\x03"); break;  // Ctrl+C -> SIGINT
                case 4:      inject_key("\x04"); break;  // Ctrl+D -> EOF
                case 8:
                case 127:    inject_key("\b");   break;  // backspace
                default:
                    if (ch >= 32 && ch < 127) inject_key(std::string(1, (char)ch));
                    break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#else
    // non-Windows builds: interactive mode is unused (tests inject keys,
    // demos run from a script file)
    (void)std::cin;
    while (!halted_) std::this_thread::sleep_for(std::chrono::milliseconds(50));
#endif
}
