// The VT pieces added on 2026-12-05: DEC line drawing, IRM, LNM, DECRQM, CSI 14/16/18 t, size and font requests
// (CSI 8 t, DECSLPP, DECSCPP, OSC 50), XTVERSION, DECXCPR. No window.   vt_features_test.bat
#include <windows.h>

#include <cstdio>
#include <string>

#include "../src/terminal.h"

static int g_fail = 0;

static void Check(const char* what, bool ok, const std::string& got = {})
{
    printf("%-44s %s %s\n", what, ok ? "bien" : "MAL", ok ? "" : got.c_str());
    g_fail += !ok;
}

static std::string Line(Terminal& t, int y, int n)
{
    const std::wstring w = t.GetText(0, y, n - 1, y);
    std::string s;
    for (wchar_t c : w)
        s += c < 0x80 ? static_cast<char>(c) : '#';
    return s;
}

static std::string Esc(const std::string& s)
{
    std::string o;
    for (char c : s)
        o += c == 0x1b ? std::string("ESC") : std::string(1, c);
    return o;
}

int main()
{
    {
        Terminal t(20, 5);
        const char* s = "\x1b(0lqk\x1b(Bok\x0e\x1b)0x\x0fx";
        t.Write(s, strlen(s));
        const std::wstring w = t.GetText(0, 0, 7, 0);
        Check("DEC: lqk -> esquinas y linea", w.size() >= 3 && w[0] == 0x250C && w[1] == 0x2500 && w[2] == 0x2510);
        Check("DEC: ESC ( B vuelve a ASCII", w.size() >= 5 && w[3] == 'o' && w[4] == 'k');
        Check("DEC: SO usa G1 (graficos), SI vuelve", w.size() >= 7 && w[5] == 0x2502 && w[6] == 'x');
    }
    {
        Terminal t(20, 5);
        const char* s = "abcdef\r\x1b[4hXY\x1b[4lZ";
        t.Write(s, strlen(s));
        Check("IRM: inserta y empuja", Line(t, 0, 8) == "XYZbcdef", Line(t, 0, 9));
    }
    {
        Terminal t(20, 5);
        t.lfReturns = false;
        const char* s = "abc\n1\x1b[20hdef\n2";
        t.Write(s, strlen(s));
        Check("LNM apagado: LF no vuelve", Line(t, 1, 5) == "   1d", Line(t, 1, 5));
        Check("LNM: LF vuelve a la columna 0", Line(t, 2, 1) == "2", Line(t, 2, 3));
    }
    {
        Terminal t(80, 24);
        const char* s = "\x1b[?2004h\x1b[?2004$p\x1b[?25$p\x1b[?9999$p\x1b[4$p\x1b[>q\x1b[?6n\x1b[18t\x1b[14t";
        t.Write(s, strlen(s));
        const std::string r = t.TakeReplies();
        Check("DECRQM 2004 encendido", r.find("\x1b[?2004;1$y") != std::string::npos, Esc(r));
        Check("DECRQM 25 encendido", r.find("\x1b[?25;1$y") != std::string::npos, Esc(r));
        Check("DECRQM desconocido = 0", r.find("\x1b[?9999;0$y") != std::string::npos, Esc(r));
        Check("DECRQM IRM apagado", r.find("\x1b[4;2$y") != std::string::npos, Esc(r));
        Check("XTVERSION", r.find("\x1bP>|FastTerm\x1b\\") != std::string::npos, Esc(r));
        Check("DECXCPR", r.find("\x1b[?1;1;1R") != std::string::npos, Esc(r));
        Check("CSI 18 t = 24x80", r.find("\x1b[8;24;80t") != std::string::npos, Esc(r));
        Check("CSI 14 t sin medidas: nada", r.find(";720t") == std::string::npos && r.find("\x1b[6;") == std::string::npos, Esc(r));
        t.SetPixelInfo(9, 18, L"Cascadia Mono", 10.5);
        const char* q = "\x1b[14t\x1b[16t\x1b]50;?\x07";
        t.Write(q, strlen(q));
        const std::string r2 = t.TakeReplies();
        Check("CSI 14 t = 432x720 px", r2.find("\x1b[4;432;720t") != std::string::npos, Esc(r2));
        Check("CSI 16 t = celda 18x9", r2.find("\x1b[6;18;9t") != std::string::npos, Esc(r2));
        Check("OSC 50 ? = fuente", r2.find("\x1b]50;Cascadia Mono:size=10.5\x1b\\") != std::string::npos, Esc(r2));
    }
    {
        Terminal t(80, 24);
        ConfigRequest q;
        Check("sin peticion", !t.TakeRequest(q));
        const char* s = "\x1b[8;483;1916t";
        t.Write(s, strlen(s));
        Check("CSI 8 t: aviso", t.requestChanged.load());
        Check("CSI 8 t: 1916x483", t.TakeRequest(q) && q.cols == 1916 && q.rows == 483);
        const char* s2 = "\x1b]50;xft:Consolas:size=2\x1b\\\x1b[40t\x1b[132$|";
        t.Write(s2, strlen(s2));
        ConfigRequest q2;
        const bool got2 = t.TakeRequest(q2);
        char dbg[128];
        snprintf(dbg, sizeof dbg, "%d pt=%g font=%ls rows=%d cols=%d", got2, q2.pt, q2.font.c_str(), q2.rows, q2.cols);
        Check("OSC 50 + DECSLPP + DECSCPP juntos", got2 && q2.pt == 2 && q2.font == L"Consolas" &&
              q2.rows == 40 && q2.cols == 132, dbg);
        const char* s3 = "\x1b]50;12\x07";
        t.Write(s3, strlen(s3));
        ConfigRequest q3;
        Check("OSC 50 ; 12", t.TakeRequest(q3) && q3.pt == 12 && q3.font.empty());
        const char* s4 = "\x1b]50;\x1b[31mX:size=9\x07";
        t.Write(s4, strlen(s4));
        ConfigRequest q4;
        const bool got = t.TakeRequest(q4);
        Check("OSC 50 con ESC dentro: sin controles", !got || q4.font.find(L'\x1b') == std::wstring::npos);
    }
    printf("%s\n", g_fail ? "HAY FALLOS" : "todo bien");
    return g_fail ? 1 : 0;
}
