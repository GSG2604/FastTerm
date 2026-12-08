// Random and mutated VT into the terminal, built with AddressSanitizer: any out-of-bounds read/write or
// crash stops it with a report. Also resizes (reflow), alternate screen and snapshots between pieces.
//   fuzz_vt.bat [seconds]
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../src/terminal.h"

static unsigned g_r = 12345;
static unsigned R() { g_r = g_r * 1103515245 + 12345; return g_r >> 8; }

// pieces that make parsers go wrong: sequence starts, big and negative-looking numbers, many params, wide chars
static const char* const kBits[] = {
    "\x1b[", "\x1b]", "\x1bP", "\x1b_", "\x1b^", "\x1bX", "\x1b(", "\x1b)", "\x1b#", "\x1b\\", "\x07", ";", ":", "?",
    ">", "=", "$", " ", "!", "\"", "'", "65535", "99999999999", "0", "1", "-1", "\r", "\n", "\t", "\b", "\x0e", "\x0f",
    "\x7f", "\xc2\x9b", "\xe6\x97\xa5", "\xf0\x9f\x98\x80", "e\xcc\x81", "\xff", "\xc0", "\xed\xa0\x80",
    "52;c;", "0;", "4;", "8;;", "10;?", "11;?", "4;300;?", "?1049h", "?1049l", "?2026h", "?2026l", "?3h", "r", "L",
    "M", "@", "P", "X", "S", "T", "b", "J", "K", "H", "m", "38;2;", "48;5;", "4:3", "n", "6n", "c", ">c", "t", "4h", "4l", "20h", "20l", "$p", "$|", "(0", ")0", "\x0e", "\x0f", "8;", "14t", "18t", "50;", "50;?", ">q",
};

int main(int argc, char** argv)
{
    const int seconds = argc > 1 ? atoi(argv[1]) : 60;
    g_r = GetTickCount();
    printf("semilla %u\n", g_r);
    const DWORD end = GetTickCount() + seconds * 1000;
    long long bytes = 0, rounds = 0;
    while (GetTickCount() < end)
    {
        Terminal term(1 + R() % 200, 1 + R() % 60);
        Snapshot snap;
        uint64_t gen = 0;
        for (int piece = 0; piece < 200; ++piece)
        {
            std::string s;
            const int n = 1 + R() % 64;
            for (int k = 0; k < n; ++k)
            {
                const unsigned c = R() % 10;
                if (c < 6)
                    s += kBits[R() % (sizeof(kBits) / sizeof(kBits[0]))];
                else if (c < 9)
                    s += static_cast<char>(R() & 255);
                else
                    s += std::string(1 + R() % 300, static_cast<char>('a' + R() % 26));
            }
            term.Write(s.data(), s.size());
            bytes += s.size();
            switch (R() % 16)
            {
            case 0: term.Resize(1 + R() % 200, 1 + R() % 60); break;
            case 1: term.TakeSnapshot(gen, snap); break;
            case 2: term.TakeReplies(); break;
            default: break;
            }
        }
        ++rounds;
    }
    printf("%lld terminales, %.1f MB sin fallos\n", rounds, bytes / 1e6);
    return 0;
}
