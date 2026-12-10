/*
    SPDX-FileCopyrightText: 2026 Tommaso Bendinelli

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "proposalworddiff.h"

#include <KLocalizedString>

#include <QFont>
#include <QFontDatabase>
#include <QHash>
#include <QPalette>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <functional>
#include <vector>

namespace Thoughts
{
namespace
{
// Larger stretches (about 2,000 tokens or lines on each side) are shown as removed, then added.
constexpr qint64 MaximumDiffCells = 4'000'000;

enum class Step { Keep, Remove, Add };
struct DiffStep {
    Step step;
    int before;
    int after;
};

// Longest common subsequence of two sequences, @p equal(i, j) comparing their elements.
template<typename Equal>
QList<DiffStep> diffSteps(int beforeCount, int afterCount, Equal equal)
{
    QList<DiffStep> steps;
    int prefix = 0;
    while (prefix < beforeCount && prefix < afterCount && equal(prefix, prefix)) {
        ++prefix;
    }
    int suffix = 0;
    while (suffix < beforeCount - prefix && suffix < afterCount - prefix && equal(beforeCount - 1 - suffix, afterCount - 1 - suffix)) {
        ++suffix;
    }
    for (int index = 0; index < prefix; ++index) {
        steps.append({Step::Keep, index, index});
    }
    const int before = beforeCount - prefix - suffix;
    const int after = afterCount - prefix - suffix;
    if (qint64(before + 1) * qint64(after + 1) > MaximumDiffCells) {
        for (int index = 0; index < before; ++index) {
            steps.append({Step::Remove, prefix + index, -1});
        }
        for (int index = 0; index < after; ++index) {
            steps.append({Step::Add, -1, prefix + index});
        }
    } else {
        // common[i * (after + 1) + j]: the common length of before[i…] and after[j…].
        std::vector<int> common(size_t(before + 1) * size_t(after + 1), 0);
        const auto at = [after](int i, int j) { return size_t(i) * size_t(after + 1) + size_t(j); };
        for (int i = before - 1; i >= 0; --i) {
            for (int j = after - 1; j >= 0; --j) {
                common[at(i, j)] = equal(prefix + i, prefix + j) ? common[at(i + 1, j + 1)] + 1 : std::max(common[at(i + 1, j)], common[at(i, j + 1)]);
            }
        }
        int i = 0;
        int j = 0;
        while (i < before || j < after) {
            if (i < before && j < after && equal(prefix + i, prefix + j)) {
                steps.append({Step::Keep, prefix + i, prefix + j});
                ++i;
                ++j;
            } else if (i < before && (j == after || common[at(i + 1, j)] >= common[at(i, j + 1)])) {
                steps.append({Step::Remove, prefix + i, -1});
                ++i;
            } else {
                steps.append({Step::Add, -1, prefix + j});
                ++j;
            }
        }
    }
    for (int index = 0; index < suffix; ++index) {
        steps.append({Step::Keep, beforeCount - suffix + index, afterCount - suffix + index});
    }
    return steps;
}

// Kept runs and changed runs, alternating; a changed run lists its removed, then its added elements.
struct Segment {
    bool keep = false;
    QList<int> before;
    QList<int> after;
};

QList<Segment> segmentsOf(const QList<DiffStep> &steps)
{
    QList<Segment> segments;
    for (const DiffStep &step : steps) {
        const bool keep = step.step == Step::Keep;
        if (segments.isEmpty() || segments.constLast().keep != keep) {
            segments.append(Segment {keep, {}, {}});
        }
        Segment &segment = segments.last();
        if (step.before >= 0) {
            segment.before.append(step.before);
        }
        if (step.after >= 0) {
            segment.after.append(step.after);
        }
    }
    return segments;
}

int tokensLength(const QList<int> &indices, const QList<ProposalTextToken> &tokens)
{
    int length = 0;
    for (const int index : indices) {
        length += tokens.at(index).text.size() + (tokens.at(index).spaceBefore ? 1 : 0);
    }
    return length;
}

// A short kept stretch between two larger changes ("the", a comma) is folded into them, so a
// rewritten sentence reads as removed, then added, not as confetti (the semantic clean-up of
// diff-match-patch).
void foldShortKeptRuns(QList<Segment> &segments, const QList<ProposalTextToken> &before, const QList<ProposalTextToken> &after)
{
    bool folded = true;
    while (folded) {
        folded = false;
        for (int index = 1; index + 1 < segments.size(); ++index) {
            const Segment &kept = segments.at(index);
            const Segment &previous = segments.at(index - 1);
            const Segment &next = segments.at(index + 1);
            if (!kept.keep || previous.keep || next.keep) {
                continue;
            }
            const int keptLength = tokensLength(kept.after, after);
            const int previousLength = std::max(tokensLength(previous.before, before), tokensLength(previous.after, after));
            const int nextLength = std::max(tokensLength(next.before, before), tokensLength(next.after, after));
            if (keptLength > previousLength || keptLength > nextLength) {
                continue;
            }
            Segment merged = previous;
            merged.before += kept.before + next.before;
            merged.after += kept.after + next.after;
            segments[index - 1] = merged;
            segments.remove(index, 2);
            folded = true;
            break;
        }
    }
}

struct TextStyle {
    bool italic = false;
    bool bold = false;
    bool mono = false;
    bool operator==(const TextStyle &other) const
    {
        return italic == other.italic && bold == other.bold && mono == other.mono;
    }
};

const QSet<QString> &citeMacros()
{
    static const QSet<QString> macros {
        QStringLiteral("cite"),       QStringLiteral("citep"),     QStringLiteral("citet"),     QStringLiteral("citealp"),   QStringLiteral("citealt"),
        QStringLiteral("citeauthor"), QStringLiteral("citeyear"),  QStringLiteral("citeyearpar"), QStringLiteral("parencite"), QStringLiteral("textcite"),
        QStringLiteral("autocite"),   QStringLiteral("footcite"),  QStringLiteral("Cite"),      QStringLiteral("Citep"),     QStringLiteral("Citet"),
        QStringLiteral("Parencite"),  QStringLiteral("Textcite"),  QStringLiteral("Autocite"),  QStringLiteral("citenum"),   QStringLiteral("smartcite"),
        QStringLiteral("supercite"),
    };
    return macros;
}

const QSet<QString> &referenceMacros()
{
    static const QSet<QString> macros {
        QStringLiteral("ref"),        QStringLiteral("Cref"),     QStringLiteral("cref"),        QStringLiteral("autoref"),       QStringLiteral("Autoref"),
        QStringLiteral("eqref"),      QStringLiteral("pageref"),  QStringLiteral("nameref"),     QStringLiteral("Nameref"),       QStringLiteral("vref"),
        QStringLiteral("Vref"),       QStringLiteral("cpageref"), QStringLiteral("Cpageref"),    QStringLiteral("subref"),        QStringLiteral("labelcref"),
        QStringLiteral("namecref"),   QStringLiteral("nameCref"), QStringLiteral("lcnamecref"),  QStringLiteral("crefrange"),     QStringLiteral("Crefrange"),
        QStringLiteral("cpagerefrange"),
    };
    return macros;
}

// Macros that print nothing, with the number of arguments they take.
const QHash<QString, int> &silentMacros()
{
    static const QHash<QString, int> macros {
        {QStringLiteral("allowbreak"), 0},   {QStringLiteral("noindent"), 0},     {QStringLiteral("indent"), 0},      {QStringLiteral("nolinebreak"), 0},
        {QStringLiteral("pagebreak"), 0},    {QStringLiteral("nopagebreak"), 0},  {QStringLiteral("newpage"), 0},     {QStringLiteral("clearpage"), 0},
        {QStringLiteral("cleardoublepage"), 0}, {QStringLiteral("smallskip"), 0}, {QStringLiteral("medskip"), 0},     {QStringLiteral("bigskip"), 0},
        {QStringLiteral("centering"), 0},    {QStringLiteral("raggedright"), 0},  {QStringLiteral("raggedleft"), 0},  {QStringLiteral("protect"), 0},
        {QStringLiteral("relax"), 0},        {QStringLiteral("leavevmode"), 0},   {QStringLiteral("xspace"), 0},      {QStringLiteral("hfill"), 0},
        {QStringLiteral("vfill"), 0},        {QStringLiteral("null"), 0},         {QStringLiteral("unskip"), 0},      {QStringLiteral("ignorespaces"), 0},
        {QStringLiteral("FloatBarrier"), 0}, {QStringLiteral("maketitle"), 0},    {QStringLiteral("normalsize"), 0},  {QStringLiteral("small"), 0},
        {QStringLiteral("footnotesize"), 0}, {QStringLiteral("scriptsize"), 0},   {QStringLiteral("tiny"), 0},        {QStringLiteral("large"), 0},
        {QStringLiteral("Large"), 0},        {QStringLiteral("LARGE"), 0},        {QStringLiteral("huge"), 0},        {QStringLiteral("Huge"), 0},
        {QStringLiteral("selectfont"), 0},   {QStringLiteral("sloppy"), 0},       {QStringLiteral("fussy"), 0},       {QStringLiteral("hline"), 0},
        {QStringLiteral("toprule"), 0},      {QStringLiteral("midrule"), 0},      {QStringLiteral("bottomrule"), 0},  {QStringLiteral("strut"), 0},
        {QStringLiteral("frenchspacing"), 0}, {QStringLiteral("nonfrenchspacing"), 0}, {QStringLiteral("balance"), 0}, {QStringLiteral("nobreak"), 0},
        {QStringLiteral("label"), 1},        {QStringLiteral("index"), 1},        {QStringLiteral("vspace"), 1},      {QStringLiteral("hspace"), 1},
        {QStringLiteral("phantom"), 1},      {QStringLiteral("hphantom"), 1},     {QStringLiteral("vphantom"), 1},    {QStringLiteral("enlargethispage"), 1},
        {QStringLiteral("color"), 1},        {QStringLiteral("pagestyle"), 1},    {QStringLiteral("thispagestyle"), 1}, {QStringLiteral("nocite"), 1},
        {QStringLiteral("cline"), 1},        {QStringLiteral("cmidrule"), 1},     {QStringLiteral("addvspace"), 1},   {QStringLiteral("linespread"), 1},
        {QStringLiteral("setlength"), 2},    {QStringLiteral("addtolength"), 2},  {QStringLiteral("setcounter"), 2},  {QStringLiteral("addtocounter"), 2},
        {QStringLiteral("fontsize"), 2},     {QStringLiteral("rule"), 2},
    };
    return macros;
}

// Macros that print a space.
const QSet<QString> &spaceMacros()
{
    static const QSet<QString> macros {QStringLiteral("par"),   QStringLiteral("newline"), QStringLiteral("linebreak"), QStringLiteral("quad"),
                                       QStringLiteral("qquad"), QStringLiteral("enspace"), QStringLiteral("thinspace"), QStringLiteral("enskip")};
    return macros;
}

const QHash<QString, QString> &symbolMacros()
{
    static const QHash<QString, QString> macros {
        {QStringLiteral("ldots"), QStringLiteral("…")},          {QStringLiteral("dots"), QStringLiteral("…")},
        {QStringLiteral("textellipsis"), QStringLiteral("…")},   {QStringLiteral("textendash"), QStringLiteral("–")},
        {QStringLiteral("textemdash"), QStringLiteral("—")},     {QStringLiteral("textquoteleft"), QStringLiteral("‘")},
        {QStringLiteral("textquoteright"), QStringLiteral("’")}, {QStringLiteral("textquotedblleft"), QStringLiteral("“")},
        {QStringLiteral("textquotedblright"), QStringLiteral("”")}, {QStringLiteral("S"), QStringLiteral("§")},
        {QStringLiteral("textsection"), QStringLiteral("§")},    {QStringLiteral("P"), QStringLiteral("¶")},
        {QStringLiteral("dag"), QStringLiteral("†")},            {QStringLiteral("textdagger"), QStringLiteral("†")},
        {QStringLiteral("ddag"), QStringLiteral("‡")},           {QStringLiteral("copyright"), QStringLiteral("©")},
        {QStringLiteral("textcopyright"), QStringLiteral("©")},  {QStringLiteral("textregistered"), QStringLiteral("®")},
        {QStringLiteral("texttrademark"), QStringLiteral("™")},  {QStringLiteral("textdegree"), QStringLiteral("°")},
        {QStringLiteral("textbackslash"), QStringLiteral("\\")}, {QStringLiteral("textasciitilde"), QStringLiteral("~")},
        {QStringLiteral("textasciicircum"), QStringLiteral("^")}, {QStringLiteral("textbar"), QStringLiteral("|")},
        {QStringLiteral("textless"), QStringLiteral("<")},       {QStringLiteral("textgreater"), QStringLiteral(">")},
        {QStringLiteral("textunderscore"), QStringLiteral("_")}, {QStringLiteral("textbullet"), QStringLiteral("•")},
        {QStringLiteral("textperiodcentered"), QStringLiteral("·")}, {QStringLiteral("textpm"), QStringLiteral("±")},
        {QStringLiteral("texttimes"), QStringLiteral("×")},      {QStringLiteral("textmu"), QStringLiteral("µ")},
        {QStringLiteral("LaTeX"), QStringLiteral("LaTeX")},      {QStringLiteral("TeX"), QStringLiteral("TeX")},
        {QStringLiteral("LaTeXe"), QStringLiteral("LaTeX2ε")},   {QStringLiteral("ss"), QStringLiteral("ß")},
        {QStringLiteral("ae"), QStringLiteral("æ")},             {QStringLiteral("AE"), QStringLiteral("Æ")},
        {QStringLiteral("oe"), QStringLiteral("œ")},             {QStringLiteral("OE"), QStringLiteral("Œ")},
        {QStringLiteral("o"), QStringLiteral("ø")},              {QStringLiteral("O"), QStringLiteral("Ø")},
        {QStringLiteral("aa"), QStringLiteral("å")},             {QStringLiteral("AA"), QStringLiteral("Å")},
        {QStringLiteral("l"), QStringLiteral("ł")},              {QStringLiteral("L"), QStringLiteral("Ł")},
        {QStringLiteral("i"), QStringLiteral("ı")},              {QStringLiteral("j"), QStringLiteral("ȷ")},
        {QStringLiteral("euro"), QStringLiteral("€")},           {QStringLiteral("texteuro"), QStringLiteral("€")},
        {QStringLiteral("pounds"), QStringLiteral("£")},         {QStringLiteral("textsterling"), QStringLiteral("£")},
        {QStringLiteral("checkmark"), QStringLiteral("✓")},      {QStringLiteral("slash"), QStringLiteral("/")},
        {QStringLiteral("textpercent"), QStringLiteral("%")},
    };
    return macros;
}

// Accents written \c{c}, \v{s}…: their combining marks.
const QHash<QString, QChar> &letterAccents()
{
    static const QHash<QString, QChar> accents {
        {QStringLiteral("c"), QChar(0x0327)}, {QStringLiteral("v"), QChar(0x030C)}, {QStringLiteral("u"), QChar(0x0306)},
        {QStringLiteral("H"), QChar(0x030B)}, {QStringLiteral("k"), QChar(0x0328)}, {QStringLiteral("r"), QChar(0x030A)},
        {QStringLiteral("d"), QChar(0x0323)}, {QStringLiteral("b"), QChar(0x0331)}, {QStringLiteral("t"), QChar(0x0361)},
    };
    return accents;
}

QChar symbolAccent(QChar symbol)
{
    switch (symbol.unicode()) {
    case '\'':
        return QChar(0x0301);
    case '`':
        return QChar(0x0300);
    case '"':
        return QChar(0x0308);
    case '^':
        return QChar(0x0302);
    case '~':
        return QChar(0x0303);
    case '=':
        return QChar(0x0304);
    case '.':
        return QChar(0x0307);
    default:
        return QChar();
    }
}

bool isMathEnvironment(const QString &name)
{
    static const QSet<QString> environments {
        QStringLiteral("equation"), QStringLiteral("align"),   QStringLiteral("gather"), QStringLiteral("multline"), QStringLiteral("eqnarray"),
        QStringLiteral("flalign"),  QStringLiteral("alignat"), QStringLiteral("math"),   QStringLiteral("displaymath"),
    };
    QString base = name;
    if (base.endsWith(QLatin1Char('*'))) {
        base.chop(1);
    }
    return environments.contains(base);
}

// Environments whose \begin and \end print nothing a reader needs to see.
bool isLayoutEnvironment(const QString &name)
{
    static const QSet<QString> environments {
        QStringLiteral("itemize"), QStringLiteral("enumerate"), QStringLiteral("description"), QStringLiteral("center"),  QStringLiteral("flushleft"),
        QStringLiteral("flushright"), QStringLiteral("quote"), QStringLiteral("quotation"),   QStringLiteral("document"), QStringLiteral("abstract"),
        QStringLiteral("small"),   QStringLiteral("footnotesize"), QStringLiteral("minipage"),
    };
    return environments.contains(name);
}

bool isWordCharacter(QChar character)
{
    return character.isLetterOrNumber() || character.isMark();
}

bool isWordConnector(QChar character)
{
    return character == QLatin1Char('-') || character == QLatin1Char('.') || character == QLatin1Char('/') || character == QLatin1Char('_')
        || character == QLatin1Char('\'') || character == QChar(0x2019);
}

class LatexReader
{
public:
    explicit LatexReader(const QString &source)
        : m_source(source)
    {
    }

    QList<ProposalTextToken> read()
    {
        parse(0, int(m_source.size()), TextStyle {});
        flush();
        return m_tokens;
    }

private:
    QChar at(int index) const
    {
        return index >= 0 && index < m_source.size() ? m_source.at(index) : QChar();
    }

    // The index of the brace closing the group that opens at @p open, or @p end.
    int groupEnd(int open, int end, QChar opening = QLatin1Char('{'), QChar closing = QLatin1Char('}')) const
    {
        int depth = 0;
        for (int index = open; index < end; ++index) {
            const QChar character = m_source.at(index);
            if (character == QLatin1Char('\\')) {
                ++index;
            } else if (character == QLatin1Char('%')) {
                while (index < end && m_source.at(index) != QLatin1Char('\n')) {
                    ++index;
                }
            } else if (character == opening || (opening == QLatin1Char('[') && character == QLatin1Char('{'))) {
                ++depth;
            } else if (character == closing || (opening == QLatin1Char('[') && character == QLatin1Char('}'))) {
                if (--depth == 0) {
                    return character == closing ? index : end;
                }
            }
        }
        return end;
    }

    void skipSpaces(int &index, int end) const
    {
        while (index < end && m_source.at(index).isSpace()) {
            ++index;
        }
    }

    // A required argument from @p index: a group's inside, else one character or one macro.
    struct Range {
        int begin = 0;
        int end = 0;
    };
    Range readArgument(int &index, int end) const
    {
        skipSpaces(index, end);
        if (index >= end) {
            return {end, end};
        }
        if (m_source.at(index) == QLatin1Char('{')) {
            const int close = groupEnd(index, end);
            const Range range {index + 1, close};
            index = std::min(close + 1, end);
            return range;
        }
        const int begin = index;
        if (m_source.at(index) == QLatin1Char('\\')) {
            ++index;
            if (index < end && m_source.at(index).isLetter()) {
                while (index < end && m_source.at(index).isLetter()) {
                    ++index;
                }
                // TeX drops the spaces after a control word (na\"\i ve).
                const Range range {begin, index};
                skipSpaces(index, end);
                return range;
            }
            index = std::min(index + 1, end);
        } else {
            ++index;
        }
        return {begin, index};
    }

    // An optional argument right at @p index, if there is one.
    bool readOptional(int &index, int end, Range *range = nullptr) const
    {
        if (index >= end || m_source.at(index) != QLatin1Char('[')) {
            return false;
        }
        const int close = groupEnd(index, end, QLatin1Char('['), QLatin1Char(']'));
        if (range) {
            *range = {index + 1, close};
        }
        index = std::min(close + 1, end);
        return true;
    }

    QString text(const Range &range) const
    {
        return m_source.mid(range.begin, std::max(0, range.end - range.begin));
    }

    void space()
    {
        flush();
        m_space = true;
    }

    void addToken(ProposalTextToken::Kind kind, const QString &text, const TextStyle &style = {})
    {
        flush();
        ProposalTextToken token;
        token.kind = kind;
        token.text = text;
        token.italic = style.italic;
        token.bold = style.bold;
        token.spaceBefore = m_space;
        m_space = false;
        m_tokens.append(token);
    }

    void appendText(const QString &text, const TextStyle &style)
    {
        if (text.isEmpty()) {
            return;
        }
        if (!m_chunk.isEmpty() && !(m_chunkStyle == style)) {
            flush();
        }
        if (m_chunk.isEmpty()) {
            m_chunkStyle = style;
            m_chunkSpace = m_space;
            m_space = false;
        }
        m_chunk += text;
    }

    // Splits the text since the last space into words and punctuation (code stays whole).
    void flush()
    {
        if (m_chunk.isEmpty()) {
            return;
        }
        const QString chunk = m_chunk.normalized(QString::NormalizationForm_C);
        m_chunk.clear();
        bool spaceBefore = m_chunkSpace;
        const auto add = [&](ProposalTextToken::Kind kind, const QString &text) {
            ProposalTextToken token;
            token.kind = kind;
            token.text = text;
            token.italic = m_chunkStyle.italic;
            token.bold = m_chunkStyle.bold;
            token.spaceBefore = spaceBefore;
            spaceBefore = false;
            m_tokens.append(token);
        };
        if (m_chunkStyle.mono) {
            add(ProposalTextToken::Code, chunk);
            return;
        }
        const int size = int(chunk.size());
        int index = 0;
        while (index < size) {
            if (isWordCharacter(chunk.at(index))) {
                const int begin = index++;
                while (index < size) {
                    if (isWordCharacter(chunk.at(index))) {
                        ++index;
                    } else if (index + 1 < size && isWordConnector(chunk.at(index)) && isWordCharacter(chunk.at(index + 1))) {
                        index += 2;
                    } else {
                        break;
                    }
                }
                add(ProposalTextToken::Word, chunk.mid(begin, index - begin));
            } else {
                const int length = chunk.at(index).isHighSurrogate() && index + 1 < size ? 2 : 1;
                add(ProposalTextToken::Punctuation, chunk.mid(index, length));
                index += length;
            }
        }
    }

    void parse(int begin, int end, TextStyle style)
    {
        int index = begin;
        while (index < end) {
            const QChar character = m_source.at(index);
            if (character == QLatin1Char('\\')) {
                index = readMacro(index, end, style);
            } else if (character == QLatin1Char('{')) {
                const int close = groupEnd(index, end);
                parse(index + 1, close, style);
                index = std::min(close + 1, end);
            } else if (character == QLatin1Char('}')) {
                ++index;
            } else if (character == QLatin1Char('%')) {
                int lineEnd = index;
                while (lineEnd < end && m_source.at(lineEnd) != QLatin1Char('\n')) {
                    ++lineEnd;
                }
                const QString comment = m_source.mid(index, lineEnd - index).trimmed();
                if (comment.size() > 1) {
                    addToken(ProposalTextToken::Comment, comment);
                }
                index = lineEnd;
            } else if (character == QLatin1Char('$')) {
                const bool display = at(index + 1) == QLatin1Char('$');
                const QString closing = display ? QStringLiteral("$$") : QStringLiteral("$");
                int close = index + int(closing.size());
                while (close < end && !(m_source.mid(close, closing.size()) == closing)) {
                    close += m_source.at(close) == QLatin1Char('\\') ? 2 : 1;
                }
                close = std::min(close + int(closing.size()), end);
                addToken(ProposalTextToken::Math, m_source.mid(index, close - index).simplified());
                index = close;
            } else if (character.isSpace()) {
                int newlines = 0;
                while (index < end && m_source.at(index).isSpace()) {
                    newlines += m_source.at(index) == QLatin1Char('\n') ? 1 : 0;
                    ++index;
                }
                if (newlines >= 2) {
                    addToken(ProposalTextToken::ParagraphBreak, QStringLiteral("¶"));
                } else {
                    space();
                }
            } else if (character == QLatin1Char('~')) {
                space();
                ++index;
            } else if (!style.mono && character == QLatin1Char('-') && at(index + 1) == QLatin1Char('-')) {
                const bool emDash = at(index + 2) == QLatin1Char('-');
                appendText(emDash ? QStringLiteral("—") : QStringLiteral("–"), style);
                index += emDash ? 3 : 2;
            } else if (!style.mono && character == QLatin1Char('`')) {
                const bool pair = at(index + 1) == QLatin1Char('`');
                appendText(pair ? QStringLiteral("“") : QStringLiteral("‘"), style);
                index += pair ? 2 : 1;
            } else if (!style.mono && character == QLatin1Char('\'') && at(index + 1) == QLatin1Char('\'')) {
                appendText(QStringLiteral("”"), style);
                index += 2;
            } else {
                appendText(QString(character), style);
                ++index;
            }
        }
    }

    // Text of an accent's argument with @p mark over its first letter.
    QString accented(const Range &argument, QChar mark) const
    {
        QString base = text(argument).trimmed();
        if (base.startsWith(QLatin1Char('{')) && base.endsWith(QLatin1Char('}'))) {
            base = base.mid(1, base.size() - 2).trimmed();
        }
        if (base == QLatin1String("\\i")) {
            base = QStringLiteral("i");
        } else if (base == QLatin1String("\\j")) {
            base = QStringLiteral("j");
        }
        if (base.isEmpty()) {
            return QString(mark);
        }
        return QString(base.left(1) + mark + base.mid(1)).normalized(QString::NormalizationForm_C);
    }

    void addChip(const QString &text)
    {
        addToken(ProposalTextToken::Reference, text.simplified());
    }

    // Reads the macro at @p index (a backslash) and returns where its arguments end.
    int readMacro(int index, int end, TextStyle &style)
    {
        int next = index + 1;
        if (next >= end) {
            return end;
        }
        const QChar symbol = m_source.at(next);
        if (!symbol.isLetter()) {
            ++next;
            switch (symbol.unicode()) {
            case '\\': {
                space();
                readOptional(next, end);
                return next;
            }
            case '%':
            case '&':
            case '#':
            case '$':
            case '_':
            case '{':
            case '}':
                appendText(QString(symbol), style);
                return next;
            case ' ':
            case '\n':
            case '\t':
            case ',':
            case ';':
            case ':':
            case '>':
                space();
                return next;
            case '!':
            case '-':
            case '/':
            case '@':
                return next;
            case '(':
            case '[': {
                const QString closing = symbol == QLatin1Char('(') ? QStringLiteral("\\)") : QStringLiteral("\\]");
                int close = int(m_source.indexOf(closing, next));
                close = close < 0 || close >= end ? end : close + int(closing.size());
                addToken(ProposalTextToken::Math, m_source.mid(index, close - index).simplified());
                return close;
            }
            default:
                break;
            }
            const QChar mark = symbolAccent(symbol);
            if (!mark.isNull()) {
                const Range argument = readArgument(next, end);
                appendText(accented(argument, mark), style);
                return next;
            }
            appendText(QString(symbol), style);
            return next;
        }

        while (next < end && m_source.at(next).isLetter()) {
            ++next;
        }
        QString name = m_source.mid(index + 1, next - index - 1);
        if (next < end && m_source.at(next) == QLatin1Char('*')) {
            ++next;
        }

        if (letterAccents().contains(name)) {
            const Range argument = readArgument(next, end);
            appendText(accented(argument, letterAccents().value(name)), style);
            return next;
        }
        if (symbolMacros().contains(name)) {
            // As in TeX, \ss e is "ße" and \LaTeX{} is "LaTeX ".
            if (next + 1 < end && m_source.at(next) == QLatin1Char('{') && m_source.at(next + 1) == QLatin1Char('}')) {
                next += 2;
            } else {
                skipSpaces(next, end);
            }
            appendText(symbolMacros().value(name), style);
            return next;
        }
        if (spaceMacros().contains(name)) {
            readOptional(next, end);
            space();
            return next;
        }
        if (silentMacros().contains(name)) {
            readOptional(next, end);
            for (int argument = 0; argument < silentMacros().value(name); ++argument) {
                readArgument(next, end);
            }
            return next;
        }

        // Declarations: the style of the rest of the group.
        if (name == QLatin1String("em") || name == QLatin1String("itshape") || name == QLatin1String("it") || name == QLatin1String("sl")
            || name == QLatin1String("slshape")) {
            style.italic = true;
            return next;
        }
        if (name == QLatin1String("bfseries") || name == QLatin1String("bf")) {
            style.bold = true;
            return next;
        }
        if (name == QLatin1String("ttfamily") || name == QLatin1String("tt")) {
            style.mono = true;
            return next;
        }
        if (name == QLatin1String("upshape")) {
            style.italic = false;
            return next;
        }
        if (name == QLatin1String("mdseries")) {
            style.bold = false;
            return next;
        }
        if (name == QLatin1String("rmfamily") || name == QLatin1String("sffamily")) {
            style.mono = false;
            return next;
        }
        if (name == QLatin1String("normalfont")) {
            style = TextStyle {};
            return next;
        }

        // Formatting with one argument.
        const auto styled = [&](TextStyle inner) {
            readOptional(next, end);
            const Range argument = readArgument(next, end);
            parse(argument.begin, argument.end, inner);
            return next;
        };
        static const QSet<QString> italicMacros {QStringLiteral("emph"), QStringLiteral("textit"), QStringLiteral("textsl")};
        static const QSet<QString> boldMacros {QStringLiteral("textbf"),        QStringLiteral("section"),   QStringLiteral("subsection"),
                                               QStringLiteral("subsubsection"), QStringLiteral("paragraph"), QStringLiteral("subparagraph"),
                                               QStringLiteral("chapter"),       QStringLiteral("part"),      QStringLiteral("title")};
        static const QSet<QString> monoMacros {QStringLiteral("texttt"), QStringLiteral("code")};
        static const QSet<QString> plainMacros {
            QStringLiteral("textrm"),     QStringLiteral("textsf"),   QStringLiteral("textnormal"),  QStringLiteral("textup"),       QStringLiteral("textmd"),
            QStringLiteral("mbox"),       QStringLiteral("fbox"),     QStringLiteral("text"),        QStringLiteral("hbox"),         QStringLiteral("underline"),
            QStringLiteral("uline"),      QStringLiteral("textsc"),   QStringLiteral("textsuperscript"), QStringLiteral("textsubscript"), QStringLiteral("sout"),
            QStringLiteral("st"),         QStringLiteral("MakeUppercase"), QStringLiteral("MakeLowercase"), QStringLiteral("makebox"), QStringLiteral("framebox"),
            QStringLiteral("caption"),    QStringLiteral("author"),   QStringLiteral("hyperref"),
        };
        if (italicMacros.contains(name)) {
            TextStyle inner = style;
            inner.italic = !style.italic || name != QLatin1String("emph");
            return styled(inner);
        }
        if (boldMacros.contains(name)) {
            TextStyle inner = style;
            inner.bold = true;
            return styled(inner);
        }
        if (monoMacros.contains(name)) {
            TextStyle inner = style;
            inner.mono = true;
            return styled(inner);
        }
        if (plainMacros.contains(name)) {
            return styled(style);
        }
        if (name == QLatin1String("enquote")) {
            appendText(QStringLiteral("“"), style);
            styled(style);
            appendText(QStringLiteral("”"), style);
            return next;
        }
        if (name == QLatin1String("url") || name == QLatin1String("path") || name == QLatin1String("nolinkurl")) {
            const Range argument = readArgument(next, end);
            TextStyle inner = style;
            inner.mono = true;
            const QStringList parts = text(argument).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
            for (const QString &part : parts) {
                appendText(part, inner);
                space();
            }
            m_space = false;
            return next;
        }
        if (name == QLatin1String("verb") || name == QLatin1String("lstinline")) {
            readOptional(next, end);
            if (next >= end) {
                return end;
            }
            const QChar delimiter = m_source.at(next);
            const QChar closing = delimiter == QLatin1Char('{') ? QLatin1Char('}') : delimiter;
            int close = int(m_source.indexOf(closing, next + 1));
            close = close < 0 || close >= end ? end : close;
            TextStyle inner = style;
            inner.mono = true;
            appendText(m_source.mid(next + 1, close - next - 1), inner);
            return std::min(close + 1, end);
        }
        if (name == QLatin1String("href")) {
            readArgument(next, end);
            return styled(style);
        }
        if (name == QLatin1String("textcolor") || name == QLatin1String("colorbox")) {
            readOptional(next, end);
            readArgument(next, end);
            return styled(style);
        }
        if (name == QLatin1String("fcolorbox")) {
            readArgument(next, end);
            readArgument(next, end);
            return styled(style);
        }
        if (name == QLatin1String("footnote") || name == QLatin1String("footnotetext")) {
            addChip(i18nc("@info a LaTeX footnote in a proposal's readable text", "footnote"));
            return styled(style);
        }
        if (name == QLatin1String("item")) {
            addToken(ProposalTextToken::Punctuation, QStringLiteral("•"));
            Range label;
            if (readOptional(next, end, &label)) {
                parse(label.begin, label.end, style);
            }
            return next;
        }

        // References: a chip with their keys.
        if (citeMacros().contains(name) || referenceMacros().contains(name)) {
            QStringList notes;
            Range optional;
            while (readOptional(next, end, &optional)) {
                notes.append(text(optional).replace(QLatin1Char('~'), QLatin1Char(' ')).simplified());
            }
            QStringList keys;
            const int keyCount = name.endsWith(QLatin1String("range")) ? 2 : 1;
            for (int argument = 0; argument < keyCount; ++argument) {
                const QStringList parts = text(readArgument(next, end)).split(QLatin1Char(','), Qt::SkipEmptyParts);
                for (const QString &part : parts) {
                    keys.append(part.trimmed());
                }
            }
            QString chip = keys.join(name.endsWith(QLatin1String("range")) ? QStringLiteral("–") : QStringLiteral(", "));
            notes.removeAll(QString());
            if (notes.size() == 1) {
                chip += QStringLiteral(", ") + notes.constFirst();
            } else if (notes.size() >= 2) {
                chip = notes.at(0) + QLatin1Char(' ') + chip + QStringLiteral(", ") + notes.at(1);
            }
            addChip(citeMacros().contains(name) ? QString(QLatin1Char('[') + chip + QLatin1Char(']')) : chip);
            return next;
        }

        if (name == QLatin1String("begin") || name == QLatin1String("end")) {
            const Range argument = readArgument(next, end);
            const QString environment = text(argument).trimmed();
            if (name == QLatin1String("begin") && isMathEnvironment(environment)) {
                const QString closing = QStringLiteral("\\end{%1}").arg(environment);
                int close = int(m_source.indexOf(closing, next));
                close = close < 0 || close >= end ? end : close + int(closing.size());
                addToken(ProposalTextToken::Math, m_source.mid(index, close - index).simplified());
                return close;
            }
            QStringList arguments;
            Range more;
            while (next < end && (m_source.at(next) == QLatin1Char('{') || m_source.at(next) == QLatin1Char('['))) {
                if (m_source.at(next) == QLatin1Char('[')) {
                    readOptional(next, end, &more);
                } else {
                    more = readArgument(next, end);
                }
                arguments.append(text(more).simplified());
            }
            if (!isLayoutEnvironment(environment)) {
                const QString label = name == QLatin1String("begin") ? environment : i18nc("@info the end of a LaTeX environment, e.g. end figure", "end %1", environment);
                addChip(arguments.isEmpty() ? label : QString(label + QLatin1Char(' ') + arguments.join(QStringLiteral(" · "))));
            }
            return next;
        }

        // An unknown macro: its name and the arguments right after it.
        QStringList arguments;
        while (next < end && (m_source.at(next) == QLatin1Char('{') || m_source.at(next) == QLatin1Char('['))) {
            Range argument;
            if (m_source.at(next) == QLatin1Char('[')) {
                readOptional(next, end, &argument);
            } else {
                argument = readArgument(next, end);
            }
            arguments.append(text(argument).simplified());
        }
        arguments.removeAll(QString());
        addChip(arguments.isEmpty() ? name : QString(name + QLatin1Char(' ') + arguments.join(QStringLiteral(" · "))));
        return next;
    }

    const QString &m_source;
    QList<ProposalTextToken> m_tokens;
    QString m_chunk;
    TextStyle m_chunkStyle;
    bool m_chunkSpace = false;
    bool m_space = false;
};

bool isBlank(const QString &line)
{
    return line.trimmed().isEmpty();
}

// The readable text of changed lines; an empty line at either end is a paragraph break too.
QList<ProposalTextToken> blockTokens(const QStringList &lines)
{
    int first = 0;
    while (first < lines.size() && isBlank(lines.at(first))) {
        ++first;
    }
    int last = int(lines.size());
    while (last > first && isBlank(lines.at(last - 1))) {
        --last;
    }
    ProposalTextToken paragraphBreak;
    paragraphBreak.kind = ProposalTextToken::ParagraphBreak;
    paragraphBreak.text = QStringLiteral("¶");
    QList<ProposalTextToken> tokens(first, paragraphBreak);
    tokens += readableProposalTokens(lines.mid(first, last - first).join(QLatin1Char('\n')));
    for (int index = last; index < lines.size(); ++index) {
        tokens.append(paragraphBreak);
    }
    return tokens;
}

ProposalSentencePair wordPair(const QStringList &beforeLines, const QStringList &afterLines)
{
    ProposalSentencePair pair;
    pair.changed = true;
    pair.beforeLines = beforeLines;
    pair.afterLines = afterLines;
    const QList<ProposalTextToken> before = blockTokens(beforeLines);
    const QList<ProposalTextToken> after = blockTokens(afterLines);
    QList<Segment> segments = segmentsOf(diffSteps(int(before.size()), int(after.size()), [&](int i, int j) { return before.at(i).sameAs(after.at(j)); }));
    foldShortKeptRuns(segments, before, after);
    pair.markupOnly = true;
    for (const Segment &segment : std::as_const(segments)) {
        if (segment.keep) {
            for (int index = 0; index < segment.before.size(); ++index) {
                pair.inlinePieces.append({ProposalTextPiece::Same, after.at(segment.after.at(index))});
                pair.beforePieces.append({ProposalTextPiece::Same, before.at(segment.before.at(index))});
                pair.afterPieces.append({ProposalTextPiece::Same, after.at(segment.after.at(index))});
            }
            continue;
        }
        pair.markupOnly = false;
        for (const int index : segment.before) {
            pair.inlinePieces.append({ProposalTextPiece::Removed, before.at(index)});
            pair.beforePieces.append({ProposalTextPiece::Removed, before.at(index)});
        }
        for (const int index : segment.after) {
            pair.inlinePieces.append({ProposalTextPiece::Added, after.at(index)});
            pair.afterPieces.append({ProposalTextPiece::Added, after.at(index)});
        }
    }
    return pair;
}

bool wordLike(const ProposalTextToken &token)
{
    return token.kind != ProposalTextToken::Punctuation;
}

// Writes @p pieces with the source's spacing: @p token writes one token, @p run wraps a run of
// removed or added ones.
QString renderPieces(const QList<ProposalTextPiece> &pieces, const std::function<QString(const ProposalTextToken &, ProposalTextPiece::Change)> &token,
                     const std::function<QString(ProposalTextPiece::Change, const QString &)> &run)
{
    QString out;
    int index = 0;
    const ProposalTextPiece *previousRunStart = nullptr;
    ProposalTextPiece::Change previousChange = ProposalTextPiece::Same;
    while (index < pieces.size()) {
        const ProposalTextPiece::Change change = pieces.at(index).change;
        int runEnd = index + 1;
        while (runEnd < pieces.size() && pieces.at(runEnd).change == change) {
            ++runEnd;
        }
        const ProposalTextToken &first = pieces.at(index).token;
        bool space = first.spaceBefore;
        if (previousRunStart && previousChange == ProposalTextPiece::Removed && change == ProposalTextPiece::Added) {
            // A replacement: apart if either side starts apart or with a word.
            space = first.spaceBefore || previousRunStart->token.spaceBefore || wordLike(first) || wordLike(previousRunStart->token);
        }
        if (index > 0 && space) {
            out += QLatin1Char(' ');
        }
        QString body;
        for (int piece = index; piece < runEnd; ++piece) {
            const ProposalTextToken &current = pieces.at(piece).token;
            if (piece > index && current.spaceBefore) {
                body += QLatin1Char(' ');
            }
            body += token(current, change);
        }
        out += change == ProposalTextPiece::Same ? body : run(change, body);
        previousRunStart = &pieces.at(index);
        previousChange = change;
        index = runEnd;
    }
    return out;
}

QString colorName(const QColor &color)
{
    return color.name(QColor::HexRgb);
}

QColor mixed(const QColor &from, const QColor &to, qreal amount)
{
    return QColor::fromRgbF(from.redF() + (to.redF() - from.redF()) * amount, from.greenF() + (to.greenF() - from.greenF()) * amount,
                            from.blueF() + (to.blueF() - from.blueF()) * amount);
}

int sentenceCount(const QStringList &lines)
{
    return int(std::count_if(lines.cbegin(), lines.cend(), [](const QString &line) { return !isBlank(line); }));
}
}

bool ProposalTextToken::sameAs(const ProposalTextToken &other) const
{
    return kind == other.kind && text == other.text && italic == other.italic && bold == other.bold;
}

ProposalDiffColors ProposalDiffColors::forPalette(const QPalette &palette)
{
    const bool dark = palette.color(QPalette::Base).lightness() < 128;
    if (dark) {
        return {QColor(0x4a, 0x1f, 0x24), QColor(0xff, 0xb3, 0xb3), QColor(0x6e, 0x2c, 0x34),
                QColor(0x17, 0x3a, 0x27), QColor(0x9e, 0xe6, 0xb8), QColor(0x22, 0x55, 0x3a)};
    }
    return {QColor(0xfb, 0xe1, 0xe1), QColor(0x9b, 0x1c, 0x1c), QColor(0xf2, 0xc2, 0xc2),
            QColor(0xd9, 0xf2, 0xe1), QColor(0x11, 0x64, 0x3a), QColor(0xb3, 0xe3, 0xc4)};
}

QStringList proposalTextLines(QString text)
{
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    if (text.isEmpty()) {
        return {};
    }
    QStringList lines = text.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    if (text.endsWith(QLatin1Char('\n')) && !lines.isEmpty() && lines.constLast().isEmpty()) {
        lines.removeLast();
    }
    return lines;
}

QString proposalLineDiff(const QString &beforeText, const QString &afterText)
{
    const QStringList before = proposalTextLines(beforeText);
    const QStringList after = proposalTextLines(afterText);
    QStringList diff;
    for (const DiffStep &step : diffSteps(int(before.size()), int(after.size()), [&](int i, int j) { return before.at(i) == after.at(j); })) {
        if (step.step == Step::Remove) {
            diff.append(QStringLiteral("- ") + before.at(step.before));
        } else if (step.step == Step::Add) {
            diff.append(QStringLiteral("+ ") + after.at(step.after));
        }
    }
    return diff.isEmpty() ? i18n("No line changes.") : diff.join(QLatin1Char('\n'));
}

QList<ProposalTextToken> readableProposalTokens(const QString &latex)
{
    return LatexReader(latex).read();
}

QList<ProposalSentencePair> proposalSentencePairs(const QString &beforeText, const QString &afterText)
{
    const QStringList before = proposalTextLines(beforeText);
    const QStringList after = proposalTextLines(afterText);
    QList<ProposalSentencePair> pairs;
    const QList<Segment> segments = segmentsOf(diffSteps(int(before.size()), int(after.size()), [&](int i, int j) { return before.at(i) == after.at(j); }));
    for (const Segment &segment : segments) {
        if (!segment.keep) {
            QStringList beforeLines;
            QStringList afterLines;
            for (const int index : segment.before) {
                beforeLines.append(before.at(index));
            }
            for (const int index : segment.after) {
                afterLines.append(after.at(index));
            }
            pairs.append(wordPair(beforeLines, afterLines));
            continue;
        }
        for (const int index : segment.after) {
            ProposalSentencePair pair;
            pair.beforeLines = {after.at(index)};
            pair.afterLines = {after.at(index)};
            for (const ProposalTextToken &token : readableProposalTokens(after.at(index))) {
                pair.inlinePieces.append({ProposalTextPiece::Same, token});
            }
            pair.beforePieces = pair.inlinePieces;
            pair.afterPieces = pair.inlinePieces;
            pairs.append(pair);
        }
    }
    return pairs;
}


QString proposalPiecesText(const QList<ProposalTextPiece> &pieces)
{
    return renderPieces(
        pieces,
        [](const ProposalTextToken &token, ProposalTextPiece::Change) -> QString {
            switch (token.kind) {
            case ProposalTextToken::Code:
                return QLatin1Char('`') + token.text + QLatin1Char('`');
            case ProposalTextToken::Reference:
                return QStringLiteral("⟨") + token.text + QStringLiteral("⟩");
            default:
                return token.text;
            }
        },
        [](ProposalTextPiece::Change change, const QString &body) -> QString {
            return change == ProposalTextPiece::Removed ? QStringLiteral("[-") + body + QStringLiteral("-]") : QStringLiteral("{+") + body + QStringLiteral("+}");
        });
}

QString proposalWordDiffHtml(const QList<ProposalSentencePair> &pairs, ProposalDiffLayout layout, const QPalette &palette, const QFont &font)
{
    const ProposalDiffColors colors = ProposalDiffColors::forPalette(palette);
    const QColor text = palette.color(QPalette::Text);
    const QColor base = palette.color(QPalette::Base);
    const QString muted = colorName(mixed(text, base, 0.45));
    const QString rule = colorName(mixed(text, base, 0.82));
    const QString chipBackground = colorName(mixed(text, base, 0.86));
    const QString chipText = colorName(mixed(text, base, 0.2));
    const qreal pointSize = font.pointSizeF() > 0 ? font.pointSizeF() : 12.0;
    const QString small = QStringLiteral("font-size:%1pt;").arg(pointSize * 0.85, 0, 'f', 1);
    // The system's fixed font first; named fallbacks where it is only an alias ("monospace").
    const QString mono = QStringLiteral("font-family:'%1','Menlo','Consolas','DejaVu Sans Mono','Courier New';")
                             .arg(QFontDatabase::systemFont(QFontDatabase::FixedFont).family().toHtmlEscaped());

    const auto tokenHtml = [&](const ProposalTextToken &token, ProposalTextPiece::Change change) -> QString {
        QString html = token.text.toHtmlEscaped();
        switch (token.kind) {
        case ProposalTextToken::Code:
        case ProposalTextToken::Math:
            html = QStringLiteral("<span style=\"%1\">%2</span>").arg(mono, html);
            break;
        case ProposalTextToken::Comment:
            html = QStringLiteral("<span style=\"%1%2%3\">%4</span>")
                       .arg(mono, small, change == ProposalTextPiece::Same ? QStringLiteral("color:%1;").arg(muted) : QString(), html);
            break;
        case ProposalTextToken::Reference: {
            // A chip: neutral, or the colour of the change it is part of, a little stronger.
            const QString background = change == ProposalTextPiece::Removed ? colorName(colors.removedChip)
                : change == ProposalTextPiece::Added                        ? colorName(colors.addedChip)
                                                                            : chipBackground;
            const QString color = change == ProposalTextPiece::Same ? QStringLiteral("color:%1;").arg(chipText) : QString();
            html = QStringLiteral("<span style=\"%1background-color:%2;%3\">&nbsp;%4&nbsp;</span>").arg(small, background, color, html);
            break;
        }
        case ProposalTextToken::ParagraphBreak:
            html = QStringLiteral("¶");
            break;
        default:
            break;
        }
        if (token.italic) {
            html = QStringLiteral("<i>") + html + QStringLiteral("</i>");
        }
        if (token.bold) {
            html = QStringLiteral("<b>") + html + QStringLiteral("</b>");
        }
        return html;
    };
    const auto runHtml = [&](ProposalTextPiece::Change change, const QString &body) -> QString {
        if (change == ProposalTextPiece::Removed) {
            return QStringLiteral("<span style=\"background-color:%1;color:%2;text-decoration:line-through;\">%3</span>")
                .arg(colorName(colors.removedBackground), colorName(colors.removedText), body);
        }
        return QStringLiteral("<span style=\"background-color:%1;color:%2;\">%3</span>").arg(colorName(colors.addedBackground), colorName(colors.addedText), body);
    };
    const auto piecesHtml = [&](const QList<ProposalTextPiece> &pieces) {
        return renderPieces(pieces, tokenHtml, runHtml);
    };
    const QString paragraphStyle = QStringLiteral("margin-top:0px;margin-bottom:8px;line-height:125%;");
    const auto paragraph = [&](const QString &body, const QString &style = QString()) {
        return QStringLiteral("<p style=\"%1%2\">%3</p>").arg(paragraphStyle, style, body);
    };
    const auto note = [&](const QString &message) {
        return paragraph(message.toHtmlEscaped(), QStringLiteral("color:%1;%2").arg(muted, small));
    };
    const auto summary = [](const ProposalSentencePair &pair) -> QString {
        const int before = sentenceCount(pair.beforeLines);
        const int after = sentenceCount(pair.afterLines);
        if (before == 0 && after == 0) {
            const qsizetype breaksBefore = pair.beforeLines.size();
            const qsizetype breaksAfter = pair.afterLines.size();
            return breaksBefore > breaksAfter ? i18n("Paragraph break removed") : breaksBefore < breaksAfter ? i18n("Paragraph break added") : QString();
        }
        if (before == 1 && after == 1) {
            return {};
        }
        if (before == 0) {
            return i18np("%1 sentence added", "%1 sentences added", after);
        }
        if (after == 0) {
            return i18np("%1 sentence removed", "%1 sentences removed", before);
        }
        return i18ncp("@info sentences before → after in an agent's proposal", "%2 → %1 sentence", "%2 → %1 sentences", after, before);
    };
    const QString markupOnly = i18n("Only LaTeX markup or line breaks change here. Choose LaTeX to see them.");

    if (std::none_of(pairs.cbegin(), pairs.cend(), [](const ProposalSentencePair &pair) { return pair.changed; })) {
        return QStringLiteral("<html><body>%1</body></html>").arg(note(i18n("No changes.")));
    }

    // Unchanged lines next to a change are shown, dimmed; longer unchanged stretches are counted.
    struct Row {
        enum Kind { Context, Collapsed, Change } kind;
        int pair;
        int hidden;
    };
    QList<Row> rows;
    for (int index = 0; index < pairs.size();) {
        if (pairs.at(index).changed) {
            rows.append({Row::Change, index, 0});
            ++index;
            continue;
        }
        int runEnd = index;
        while (runEnd < pairs.size() && !pairs.at(runEnd).changed) {
            ++runEnd;
        }
        const bool changeBefore = index > 0;
        const bool changeAfter = runEnd < pairs.size();
        const int hidden = (runEnd - index) - (changeBefore ? 1 : 0) - (changeAfter ? 1 : 0);
        if (hidden < 2) {
            for (int line = index; line < runEnd; ++line) {
                rows.append({Row::Context, line, 0});
            }
        } else {
            if (changeBefore) {
                rows.append({Row::Context, index, 0});
            }
            rows.append({Row::Collapsed, -1, hidden});
            if (changeAfter) {
                rows.append({Row::Context, runEnd - 1, 0});
            }
        }
        index = runEnd;
    }
    const auto collapsed = [](int hidden) { return i18np("⋯ %1 unchanged line", "⋯ %1 unchanged lines", hidden); };

    QString body;
    if (layout == ProposalDiffLayout::Inline) {
        for (const Row &row : std::as_const(rows)) {
            if (row.kind == Row::Collapsed) {
                body += note(collapsed(row.hidden));
                continue;
            }
            const ProposalSentencePair &pair = pairs.at(row.pair);
            if (row.kind == Row::Context) {
                body += paragraph(piecesHtml(pair.inlinePieces), QStringLiteral("color:%1;").arg(muted));
                continue;
            }
            const QString heading = summary(pair);
            if (!heading.isEmpty()) {
                body += QStringLiteral("<p style=\"margin-top:0px;margin-bottom:2px;color:%1;%2\">%3</p>").arg(muted, small, heading.toHtmlEscaped());
            }
            if (!pair.inlinePieces.isEmpty()) {
                body += paragraph(piecesHtml(pair.inlinePieces));
            }
            if (pair.markupOnly) {
                body += note(markupOnly);
            }
        }
        return QStringLiteral("<html><body>%1</body></html>").arg(body);
    }

    const QString border = QStringLiteral("border-top:1px solid %1;").arg(rule);
    const QString header = QStringLiteral("color:%1;%2font-weight:600;").arg(muted, small);
    body += QStringLiteral("<tr><td width=\"50%\" style=\"%1\">%2</td><td width=\"50%\" style=\"%1\">%3</td></tr>")
                .arg(header, i18nc("@title:column the text before an agent's proposal", "Current").toHtmlEscaped(),
                     i18nc("@title:column the text an agent proposes", "Proposed").toHtmlEscaped());
    const QString none = QStringLiteral("<span style=\"color:%1;\">—</span>").arg(muted);
    for (const Row &row : std::as_const(rows)) {
        if (row.kind == Row::Collapsed) {
            body += QStringLiteral("<tr><td colspan=\"2\" style=\"%1\">%2</td></tr>").arg(border, note(collapsed(row.hidden)));
            continue;
        }
        const ProposalSentencePair &pair = pairs.at(row.pair);
        if (row.kind == Row::Context) {
            body += QStringLiteral("<tr><td colspan=\"2\" style=\"%1\">%2</td></tr>")
                        .arg(border, paragraph(piecesHtml(pair.inlinePieces), QStringLiteral("color:%1;").arg(muted)));
            continue;
        }
        // The pair's caption across both columns, so the two texts start level.
        const QString heading = summary(pair);
        QString pairBorder = border;
        if (!heading.isEmpty()) {
            body += QStringLiteral("<tr><td colspan=\"2\" style=\"%1padding-bottom:0px;color:%2;%3\">%4</td></tr>").arg(border, muted, small, heading.toHtmlEscaped());
            pairBorder.clear();
        }
        const QString before = paragraph(pair.beforePieces.isEmpty() ? none : piecesHtml(pair.beforePieces));
        QString after = paragraph(pair.afterPieces.isEmpty() ? none : piecesHtml(pair.afterPieces));
        if (pair.markupOnly) {
            after += note(markupOnly);
        }
        body += QStringLiteral("<tr><td valign=\"top\" style=\"%1\">%2</td><td valign=\"top\" style=\"%1\">%3</td></tr>").arg(pairBorder, before, after);
    }
    return QStringLiteral("<html><body><table width=\"100%\" cellspacing=\"0\" cellpadding=\"5\" style=\"border-collapse:collapse;\">%1</table></body></html>").arg(body);
}
}
