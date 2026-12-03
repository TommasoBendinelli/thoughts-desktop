/*
    SPDX-FileCopyrightText: 2026 Tommaso Bendinelli

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef THOUGHTS_PROPOSALWORDDIFF_H
#define THOUGHTS_PROPOSALWORDDIFF_H

#include <QColor>
#include <QList>
#include <QString>
#include <QStringList>

#include "okularpart_export.h"

class QFont;
class QPalette;

// The Agent Edit Proposal window's readable comparison: a proposal's LaTeX before and after, as
// sentences a reader sees, with only the changed words marked. Computed on this computer from the
// proposal's own text; nothing is fetched or synchronized.
namespace Thoughts
{
// One piece of LaTeX as a reader sees it.
struct OKULARPART_EXPORT ProposalTextToken {
    enum Kind {
        Word, // letters and digits; inner - . / _ ' keep it whole (gpt-5.5, infrastructure-related)
        Punctuation, // one mark: , . ( ) ; …
        Code, // \texttt{…}, \url{…}, \verb: monospace, one token per space-separated piece
        Math, // $…$, \(…\), \[…\], math environments: kept as source
        Reference, // \cite, \Cref, \ref… (their keys) and unknown macros (name and arguments): a chip
        Comment, // % to the end of the line
        ParagraphBreak, // an empty line
    };
    Kind kind = Word;
    QString text;
    bool italic = false;
    bool bold = false;
    // Space before it in the source (a line break or ~ counts as a space).
    bool spaceBefore = false;

    // The same text in the same form, wherever it stands.
    bool sameAs(const ProposalTextToken &other) const;
};

struct ProposalTextPiece {
    enum Change { Same, Removed, Added };
    Change change = Same;
    ProposalTextToken token;
};

// A run of changed source lines and what replaces them (n lines → m lines; agents write a sentence
// per line), or one unchanged line.
struct ProposalSentencePair {
    bool changed = false;
    QStringList beforeLines;
    QStringList afterLines;
    // Both texts in one: in every changed stretch the removed words, then the added ones.
    QList<ProposalTextPiece> inlinePieces;
    // The current text (Same and Removed) and the proposed text (Same and Added).
    QList<ProposalTextPiece> beforePieces;
    QList<ProposalTextPiece> afterPieces;
    // The lines differ only in what a reader does not see (\label, spacing, line breaks…).
    bool markupOnly = false;
};

enum class ProposalDiffLayout { Inline, SideBySide };

// The colours of removed and added text, for a light or a dark palette.
struct OKULARPART_EXPORT ProposalDiffColors {
    QColor removedBackground;
    QColor removedText;
    QColor removedChip;
    QColor addedBackground;
    QColor addedText;
    QColor addedChip;
    static ProposalDiffColors forPalette(const QPalette &palette);
};

// Lines of a proposal's text (any line ending; a final line break adds no empty line).
OKULARPART_EXPORT QStringList proposalTextLines(QString text);
// The LaTeX line diff: "- old line" and "+ new line" for the lines that differ.
OKULARPART_EXPORT QString proposalLineDiff(const QString &before, const QString &after);
// What a reader sees of @p latex: formatting applied, references and unknown macros as chips.
OKULARPART_EXPORT QList<ProposalTextToken> readableProposalTokens(const QString &latex);
// Unchanged lines and runs of changed lines, in order, each changed run with its word marks.
OKULARPART_EXPORT QList<ProposalSentencePair> proposalSentencePairs(const QString &before, const QString &after);
// Plain text of @p pieces, removed runs as [-…-] and added ones as {+…+}; code in `…`, chips in ⟨…⟩.
OKULARPART_EXPORT QString proposalPiecesText(const QList<ProposalTextPiece> &pieces);
// Rich text for a QTextBrowser.
OKULARPART_EXPORT QString proposalWordDiffHtml(const QList<ProposalSentencePair> &pairs, ProposalDiffLayout layout, const QPalette &palette, const QFont &font);
}

#endif
