#include "unicode.h"

#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "unicode_tables.h"

namespace
{
    struct WidthTable
    {
        std::vector<uint8_t> w;
        WidthTable() : w(0x20000, 1)
        {
            for (const auto& r : ZERO_WIDTH)
                for (unsigned cp = r.first; cp <= r.last; ++cp)
                    w[cp] = 0;
            for (const auto& r : DOUBLE_WIDTH)
                for (unsigned cp = r.first; cp <= r.last; ++cp)
                    w[cp] = 2;
        }
    };
    const WidthTable g_width;

    // emoji-variation-sequences.txt (BMP) plus the emoji of plane 1; sorted
    constexpr CpRange EMOJI[] = {
        { 0xA9, 0xA9 }, { 0xAE, 0xAE }, { 0x203C, 0x203C }, { 0x2049, 0x2049 }, { 0x2122, 0x2122 },
        { 0x2139, 0x2139 }, { 0x2194, 0x2199 }, { 0x21A9, 0x21AA }, { 0x231A, 0x231B }, { 0x2328, 0x2328 },
        { 0x23CF, 0x23CF }, { 0x23E9, 0x23F3 }, { 0x23F8, 0x23FA }, { 0x24C2, 0x24C2 }, { 0x25AA, 0x25AB },
        { 0x25B6, 0x25B6 }, { 0x25C0, 0x25C0 }, { 0x25FB, 0x25FE }, { 0x2600, 0x2604 }, { 0x260E, 0x260E },
        { 0x2611, 0x2611 }, { 0x2614, 0x2615 }, { 0x2618, 0x2618 }, { 0x261D, 0x261D }, { 0x2620, 0x2620 },
        { 0x2622, 0x2623 }, { 0x2626, 0x2626 }, { 0x262A, 0x262A }, { 0x262E, 0x262F }, { 0x2638, 0x263A },
        { 0x2640, 0x2640 }, { 0x2642, 0x2642 }, { 0x2648, 0x2653 }, { 0x265F, 0x2660 }, { 0x2663, 0x2663 },
        { 0x2665, 0x2666 }, { 0x2668, 0x2668 }, { 0x267B, 0x267B }, { 0x267E, 0x267F }, { 0x2692, 0x2697 },
        { 0x2699, 0x2699 }, { 0x269B, 0x269C }, { 0x26A0, 0x26A1 }, { 0x26A7, 0x26A7 }, { 0x26AA, 0x26AB },
        { 0x26B0, 0x26B1 }, { 0x26BD, 0x26BE }, { 0x26C4, 0x26C5 }, { 0x26C8, 0x26C8 }, { 0x26CE, 0x26CF },
        { 0x26D1, 0x26D1 }, { 0x26D3, 0x26D4 }, { 0x26E9, 0x26EA }, { 0x26F0, 0x26F5 }, { 0x26F7, 0x26FA },
        { 0x26FD, 0x26FD }, { 0x2702, 0x2702 }, { 0x2705, 0x2705 }, { 0x2708, 0x270D }, { 0x270F, 0x270F },
        { 0x2712, 0x2712 }, { 0x2714, 0x2714 }, { 0x2716, 0x2716 }, { 0x271D, 0x271D }, { 0x2721, 0x2721 },
        { 0x2728, 0x2728 }, { 0x2733, 0x2734 }, { 0x2744, 0x2744 }, { 0x2747, 0x2747 }, { 0x274C, 0x274C },
        { 0x274E, 0x274E }, { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2763, 0x2764 }, { 0x2795, 0x2797 },
        { 0x27A1, 0x27A1 }, { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF }, { 0x2934, 0x2935 }, { 0x2B05, 0x2B07 },
        { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 }, { 0x3030, 0x3030 }, { 0x303D, 0x303D },
        { 0x3297, 0x3297 }, { 0x3299, 0x3299 }, { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF }, { 0x1F170, 0x1F171 },
        { 0x1F17E, 0x1F17F }, { 0x1F18E, 0x1F18E }, { 0x1F191, 0x1F19A }, { 0x1F1E6, 0x1F1FF }, { 0x1F201, 0x1F202 },
        { 0x1F21A, 0x1F21A }, { 0x1F22F, 0x1F22F }, { 0x1F232, 0x1F23A }, { 0x1F250, 0x1F251 }, { 0x1F300, 0x1F64F },
        { 0x1F680, 0x1F6FF }, { 0x1F7E0, 0x1F7EB }, { 0x1F7F0, 0x1F7F0 }, { 0x1F90C, 0x1F9FF }, { 0x1FA70, 0x1FAFF },
    };

    constexpr size_t MAX_CLUSTERS = 200000, MAX_CLUSTER_LEN = 24;
    std::shared_mutex g_lock;
    std::vector<std::u32string> g_clusters;
    std::unordered_map<std::u32string, uint32_t> g_ids;

    bool IsRegional(uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; }
    bool IsSkinTone(uint32_t cp) { return cp >= 0x1F3FB && cp <= 0x1F3FF; }
    bool IsKeycapBase(uint32_t cp) { return (cp >= '0' && cp <= '9') || cp == '#' || cp == '*'; }

    uint32_t Decode(const std::wstring& s, size_t i, size_t& next)
    {
        const uint32_t a = s[i];
        if (a >= 0xD800 && a < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
        {
            next = i + 2;
            return 0x10000 + ((a - 0xD800) << 10) + (s[i + 1] - 0xDC00);
        }
        next = i + 1;
        return a;
    }
}

int CharWidth(uint32_t cp)
{
    if (cp < 0x20000)
        return g_width.w[cp];
    if (cp <= 0x3FFFD)
        return 2;
    return (cp >= 0xE0000 && cp <= 0xE0FFF) ? 0 : 1;
}

bool IsEmoji(uint32_t cp)
{
    size_t lo = 0, hi = sizeof(EMOJI) / sizeof(EMOJI[0]);
    while (lo < hi)
    {
        const size_t mid = (lo + hi) / 2;
        if (cp > EMOJI[mid].last)
            lo = mid + 1;
        else if (cp < EMOJI[mid].first)
            hi = mid;
        else
            return true;
    }
    return false;
}

bool IsColorEmoji(uint32_t cell)
{
    if (cell < 0xA9)
        return false;
    if (cell < CLUSTER_BASE)
        return CharWidth(cell) == 2 && IsEmoji(cell);
    const auto t = ClusterText(cell);
    if (t.empty())
        return false;
    if (t.back() == 0x20E3)
        return IsKeycapBase(t[0]);
    if (!IsEmoji(t[0]))
        return false;
    for (const auto c : t)
        if (c == 0xFE0E)
            return false;
        else if (c == 0xFE0F || IsSkinTone(c))
            return true;
    return CharWidth(t[0]) == 2 || (t.size() > 1 && IsRegional(t[0]));
}

bool JoinsCluster(uint32_t cp)
{
    // invisible format characters other than these are dropped
    if (cp == 0x200D || (cp >= 0xE0020 && cp <= 0xE007F) || (cp >= 0xE0100 && cp <= 0xE01EF))
        return true;
    return cp >= 0x300 && CharWidth(cp) == 0 && !(cp >= 0x200B && cp <= 0x200F) && !(cp >= 0x202A && cp <= 0x202E) &&
           !(cp >= 0x2060 && cp <= 0x206F) && cp != 0xFEFF && !(cp >= 0xFFF9 && cp <= 0xFFFB) && cp != 0xE0001;
}

uint32_t InternCluster(const std::u32string& seq)
{
    if (seq.size() == 1)
        return seq[0];
    if (seq.empty() || seq.size() > MAX_CLUSTER_LEN)
        return 0;
    std::unique_lock lock(g_lock);
    const auto it = g_ids.find(seq);
    if (it != g_ids.end())
        return it->second;
    if (g_clusters.size() >= MAX_CLUSTERS)
        return 0;
    const uint32_t id = CLUSTER_BASE + static_cast<uint32_t>(g_clusters.size());
    g_clusters.push_back(seq);
    g_ids.emplace(seq, id);
    return id;
}

std::u32string ClusterText(uint32_t cell)
{
    if (cell < CLUSTER_BASE)
        return std::u32string(1, static_cast<char32_t>(cell));
    std::shared_lock lock(g_lock);
    const size_t i = cell - CLUSTER_BASE;
    return i < g_clusters.size() ? g_clusters[i] : std::u32string(1, U' ');
}

void AppendUtf16(std::wstring& out, uint32_t cell)
{
    auto one = [&](uint32_t cp) {
        if (cp >= 0x10000)
        {
            out.push_back(static_cast<wchar_t>(0xD800 + ((cp - 0x10000) >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        }
        else
            out.push_back(static_cast<wchar_t>(cp));
    };
    if (cell < CLUSTER_BASE)
        one(cell);
    else
        for (const auto cp : ClusterText(cell))
            one(cp);
}

Join JoinKind(uint32_t prev, uint32_t cp)
{
    if (prev <= ' ')
        return Join::None;
    if (cp == 0xFE0F)
        return IsEmoji(ClusterText(prev)[0]) ? Join::AppendWide : Join::Append;
    if (cp == 0x20E3)
        return IsKeycapBase(ClusterText(prev)[0]) ? Join::AppendWide : Join::Append;
    if (JoinsCluster(cp))
        return (cp == 0x200D && prev < 0x80) ? Join::None : Join::Append;
    if (IsRegional(cp))
        return IsRegional(prev) ? Join::AppendWide : Join::None;
    if (!IsEmoji(cp) || prev < 0xA9)
        return Join::None;
    const auto t = ClusterText(prev);
    if (t.back() == 0x200D && IsEmoji(t[0]))
        return Join::AppendWide;
    if (IsSkinTone(cp) && IsEmoji(t[0]) && !IsSkinTone(t.back()) && t.back() != 0x200D)
        return Join::AppendWide;
    return Join::None;
}

size_t NextCluster(const std::wstring& s, size_t i, int& cells)
{
    size_t next;
    const uint32_t first = Decode(s, i, next);
    cells = CharWidth(first);
    std::u32string seq(1, static_cast<char32_t>(first));
    while (next < s.size())
    {
        size_t after;
        const uint32_t cp = Decode(s, next, after);
        if (cp < 0x300)
            break;
        const uint32_t prev = InternCluster(seq);
        const Join j = prev ? JoinKind(prev, cp) : Join::None;
        if (j != Join::None)
        {
            seq.push_back(static_cast<char32_t>(cp));
            if (j == Join::AppendWide)
                cells = 2;
        }
        else if (CharWidth(cp) != 0)
            break;
        next = after;
    }
    return next;
}

size_t PrevCluster(const std::wstring& s, size_t i)
{
    size_t at = 0, last = 0;
    while (at < i && at < s.size())
    {
        int cells;
        last = at;
        at = NextCluster(s, at, cells);
    }
    return last;
}
