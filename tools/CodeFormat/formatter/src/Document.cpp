// Document.cpp - a document kept between editor requests: incremental re-lex after an edit and range formatting that
// never annotates the whole file.
#include <algorithm>
#include <cstring>

#include "CodeFormat.h"
#include "CppScan.h"

namespace codeformat
{
namespace
{
// Index of the first token whose end is >= `offset` (tokens are sorted by offset and do not overlap).
u32 FirstTokenEndingAtOrAfter(const TokenTable& tokens, u32 offset)
{
    u32 lo = 0;
    u32 hi = tokens.Count();
    while (lo < hi)
    {
        const u32 m_MatchingNewToken = lo + (hi - lo) / 2;
        if (tokens.m_Offsets[m_MatchingNewToken] + tokens.m_Lengths[m_MatchingNewToken] < offset)
        {
            lo = m_MatchingNewToken + 1;
        }
        else
        {
            hi = m_MatchingNewToken;
        }
    }
    return lo;
}

// Index of the token that starts exactly at `offset`, or NONE.
u32 TokenStartingAt(const TokenTable& tokens, u32 from, u32 offset)
{
    u32 lo = from;
    u32 hi = tokens.Count();
    while (lo < hi)
    {
        const u32 mid = lo + (hi - lo) / 2;
        if (tokens.m_Offsets[mid] < offset)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return (lo < tokens.Count() && tokens.m_Offsets[lo] == offset) ? lo : INVALID_INDEX;
}

struct ResyncState
{
    const TokenTable* m_OldTokens;
    u32 m_FirstOldToken;        // search start in the old tokens
    u32 m_NewSuffixOffset;  // first byte of the unchanged tail, new coordinates
    std::int64_t m_OffsetDelta;  // new offset - old offset for the unchanged tail
    u32 m_FoundOldToken = INVALID_INDEX;    // old token index where the old and new tokens line up again
    u32 mid = INVALID_INDEX;      // scratch index of the equal token
};

bool StopWhenResynced(void* context, const TokenTable& lexed, u32 index)
{
    ResyncState& r = *static_cast<ResyncState*>(context);
    if (lexed.m_Offsets[index] < r.m_NewSuffixOffset)
    {
        return false;
    }
    const u32 oldOffset = static_cast<u32>(static_cast<std::int64_t>(lexed.m_Offsets[index]) - r.m_OffsetDelta);
    const u32 j = TokenStartingAt(*r.m_OldTokens, r.m_FirstOldToken, oldOffset);
    if (j == INVALID_INDEX || r.m_OldTokens->m_Lengths[j] != lexed.m_Lengths[index] ||
        r.m_OldTokens->m_Types[j] != lexed.m_Types[index])
    {
        return false;
    }
    r.m_FoundOldToken = j;
    r.mid = index;
    return true;
}

// Moves tokens [from, from + n) to `to` applying the shifts; handles overlap by choosing the copy direction.
void MoveTail(TokenTable& tokens, u32 from, u32 to, u32 count, std::int64_t offsetShift, std::int64_t lineShift)
{
    if (count == 0)
    {
        return;
    }
    std::memmove(&tokens.m_Types[to], &tokens.m_Types[from], count * sizeof(TokenType));
    std::memmove(&tokens.m_Lengths[to], &tokens.m_Lengths[from], count * sizeof(u32));
    auto shift = [&](Column<u32>& column, std::int64_t by)
    {
        if (to > from)
        {
            for (u32 i = count; i-- > 0;)
            {
                column[to + i] = static_cast<u32>(static_cast<std::int64_t>(column[from + i]) + by);
            }
        }
        else
        {
            for (u32 i = 0; i < count; ++i)
            {
                column[to + i] = static_cast<u32>(static_cast<std::int64_t>(column[from + i]) + by);
            }
        }
    };
    shift(tokens.m_Offsets, offsetShift);
    shift(tokens.m_Lines, lineShift);
    shift(tokens.m_EndLines, lineShift);
}
} // namespace

void Document::SetText(std::string newText)
{
    text = std::move(newText);
    Tokenize(text, tokens);
    ++m_Version;
}

void Document::ApplyEdit(u32 offset, u32 removeLength, std::string_view insert)
{
    ++m_Version;
    if (tokens.Count() == 0 || offset > text.size())
    {
        text.replace(std::min<std::size_t>(offset, text.size()), removeLength, insert);
        Tokenize(text, tokens);
        return;
    }
    // Restart one token before the first token that touches the edit: an appended character can extend it.
    u32 restartToken = FirstTokenEndingAtOrAfter(tokens, offset);
    restartToken = restartToken > 0 ? restartToken - 1 : 0;
    restartToken = std::min(restartToken, tokens.Count() - 1);
    // An edit in front of the first token (leading blank lines, a byte order mark) is lexed from the start of the text.
    const bool isBeforeFirstToken = offset < tokens.m_Offsets[restartToken];
    const u32 startOffset = isBeforeFirstToken ? 0 : tokens.m_Offsets[restartToken];
    const u32 startLine = isBeforeFirstToken ? 1 : tokens.m_Lines[restartToken];

    text.replace(offset, removeLength, insert);
    const std::int64_t delta = static_cast<std::int64_t>(insert.size()) - static_cast<std::int64_t>(removeLength);

    std::size_t back = startOffset;
    while (back > 0 && (text[back - 1] == ' ' || text[back - 1] == '\t' || text[back - 1] == '\r'))
    {
        --back;
    }
    const bool atLineStart = back == toolscommon::ByteOrderMarkLength(text) || back == 0 || text[back - 1] == '\n';

    scratch.Clear();
    scratch.Reserve(64);
    ResyncState resync{ &tokens, restartToken, offset + static_cast<u32>(insert.size()), delta };
    TokenizeFrom(text, startOffset, startLine, atLineStart, scratch, &StopWhenResynced, &resync);

    const u32 oldCount = tokens.Count();
    const u32 midCount =
        resync.m_FoundOldToken != INVALID_INDEX ? resync.mid : scratch.Count(); // the equal token stays an old one
    const u32 tailFrom = resync.m_FoundOldToken != INVALID_INDEX ? resync.m_FoundOldToken : oldCount;
    const u32 tailCount = oldCount - tailFrom;
    const std::int64_t lineShift =
        resync.m_FoundOldToken != INVALID_INDEX
            ? static_cast<std::int64_t>(scratch.m_Lines[resync.mid]) - tokens.m_Lines[resync.m_FoundOldToken]
            : 0;
    const u32 newCount = restartToken + midCount + tailCount;
    tokens.m_Count = oldCount;
    tokens.Reserve(std::max<std::size_t>(newCount + 16, tokens.m_Types.m_Capacity));
    MoveTail(tokens, tailFrom, restartToken + midCount, tailCount, delta, lineShift);
    for (u32 i = 0; i < midCount; ++i)
    {
        tokens.m_Types[restartToken + i] = scratch.m_Types[i];
        tokens.m_Offsets[restartToken + i] = scratch.m_Offsets[i];
        tokens.m_Lengths[restartToken + i] = scratch.m_Lengths[i];
        tokens.m_Lines[restartToken + i] = scratch.m_Lines[i];
        tokens.m_EndLines[restartToken + i] = scratch.m_EndLines[i];
    }
    tokens.m_Count = newCount;
}

void Document::FormatRange(const FormatOptions& options, Workspace& work, EditTable& edits) const
{
    SourceText source{ text, "\n" };
    const std::size_t firstBreak = text.find('\n');
    if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
    {
        source.m_LineEnding = "\r\n";
    }
    edits.Clear();
    const TokenRange scope = TokenRangeForLines(tokens, options);
    const StructureQuery query = MakeLocalQuery(source, tokens, work.m_LocalMemo);
    for (std::size_t i = 0; i < PassCount(); ++i)
    {
        const PassInfo& pass = PassAt(i);
        if (options.*(pass.m_EnabledFlag))
        {
            pass.run(source, tokens, query, scope, edits, options);
        }
    }
    // Keep only edits on the requested lines, sorted by offset (stable, so equal offsets keep their pass order).
    auto& order = work.m_EditOrder;
    order.clear();
    for (u32 e = 0; e < edits.Count(); ++e)
    {
        bool inRange = options.ranges.empty();
        for (const LineRange& range : options.ranges)
        {
            inRange = inRange || (edits.line[e] >= range.first && edits.line[e] <= range.last);
        }
        if (inRange)
        {
            order.push_back(e);
        }
    }
    std::stable_sort
    (
        order.begin(),
        order.end(),
        [&](u32 a, u32 b)
        {
            return edits.offset[a] < edits.offset[b];
        }
    );
    EditTable sorted;
    u32 cursor = 0;
    for (const u32 e : order)
    {
        if (edits.offset[e] < cursor)
        {
            continue;  // overlaps an earlier edit, as in ApplyEdits: the editor cannot apply both
        }
        cursor = edits.offset[e] + edits.m_RemoveLengths[e];
        sorted.Add
        (
            edits.offset[e],
            edits.m_RemoveLengths[e],
            edits.line[e],
            std::string_view(edits.m_TextPool).substr(edits.m_TextOffsets[e], edits.m_TextLengths[e])
        );
    }
    edits = std::move(sorted);
}
} // namespace codeformat
