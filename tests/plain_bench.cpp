// Interpreter speed on plain scrolling text (a cat), no window: the same lines write_bench.py writes,
// 50 MB in 1 MB pieces, at a few terminal sizes. Separates the interpreter from the console driver.
//   build: like parse_bench.bat, with this file
#include <windows.h>

#include <cstdio>
#include <string>

#include "../src/terminal.h"

static double Now()
{
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / f.QuadPart;
}

int main()
{
    const std::string line = "La humanidad es asombrosa, 0123456789 abcdefghijklmnopqrstuvwxyz\r\n";
    std::string piece;
    while (piece.size() < (1 << 20))
        piece += line;
    const size_t total = 50u << 20;
    const int sizes[][2] = { { 120, 30 }, { 240, 60 }, { 1916, 483 } };
    printf("%-10s %8s %12s\n", "tamaño", "MB/s", "ns/línea");
    for (auto& s : sizes)
    {
        double best = 1e9;
        for (int rep = 0; rep < 3; ++rep)
        {
            Terminal term(s[0], s[1]);
            const double t0 = Now();
            for (size_t done = 0; done < total; done += piece.size())
                term.Write(piece.data(), piece.size());
            best = std::min(best, Now() - t0);
        }
        const double lines = double(total) / line.size();
        printf("%4dx%-5d %8.1f %12.1f\n", s[0], s[1], total / best / 1e6, best / lines * 1e9);
    }
}
