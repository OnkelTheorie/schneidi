// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// User-perceived characters (graphemes: a letter with its combining marks, an emoji sequence = one) of a line, as the
// typewriter title types them (core Generators::typeCount, engine Text::Params::reveal)

#include <QString>
#include <QTextBoundaryFinder>

namespace Graphemes {

// How many graphemes `line` has
inline int count(const QString& line)
{
    QTextBoundaryFinder f(QTextBoundaryFinder::Grapheme, line);
    int n = 0;
    while (f.toNextBoundary() > 0) ++n;
    return n;
}

// The first n graphemes of `line` (n < 0 or more than it has: all of it)
inline QString first(const QString& line, int n)
{
    if (n < 0) return line;
    QTextBoundaryFinder f(QTextBoundaryFinder::Grapheme, line);
    int end = 0;
    for (int i = 0; i < n; ++i) {
        const int next = f.toNextBoundary();
        if (next < 0) break;
        end = next;
    }
    return line.left(end);
}

} // namespace Graphemes
