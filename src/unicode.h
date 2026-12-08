// Character widths and grapheme clusters (emoji sequences, combining marks).
// A cell holds one code point, or a cluster id (>= CLUSTER_BASE) from a table
// shared by every tab.
#pragma once
#include <cstdint>
#include <string>

constexpr uint32_t CLUSTER_BASE = 0x110000;  // just above the last code point; fits in 21 bits

int CharWidth(uint32_t cp);           // 0, 1 or 2 cells
bool IsEmoji(uint32_t cp);            // can be shown as emoji (with U+FE0F if needed)
bool IsColorEmoji(uint32_t cell);     // code point or cluster id: drawn with the color font
bool JoinsCluster(uint32_t cp);       // zero-width character that belongs to the previous one

// id for the sequence (its only code point when it has one); 0 = table full
uint32_t InternCluster(const std::u32string& seq);
std::u32string ClusterText(uint32_t cell);  // code point or cluster id -> code points
void AppendUtf16(std::wstring& out, uint32_t cell);

// What `cp` does right after `prev` (a code point or cluster id).
enum class Join { None, Append, AppendWide };
Join JoinKind(uint32_t prev, uint32_t cp);

// UTF-16 text (line editor): end of the cluster at `i` and the cells it takes; and the
// start of the cluster that ends at `i`.
size_t NextCluster(const std::wstring& s, size_t i, int& cells);
size_t PrevCluster(const std::wstring& s, size_t i);
