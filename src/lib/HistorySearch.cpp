/*
    SPDX-FileCopyrightText: 2013 Christian Surlykke

    SPDX-License-Identifier: GPL-2.0-or-later

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
    02110-1301  USA.
*/
#include <QApplication>
#include <QDebug>
#include <QRegExp>
#include <QTextStream>

#include "Emulation.h"
#include "HistorySearch.h"
#include "TerminalCharacterDecoder.h"

HistorySearch::HistorySearch(EmulationPtr emulation, const QRegExp &regExp, bool forwards, int startColumn, int startLine, QObject *parent)
    : QObject(parent)
    , m_emulation(emulation)
    , m_regExp(regExp)
    , m_forwards(forwards)
    , m_startColumn(startColumn)
    , m_startLine(startLine)
{
}

HistorySearch::~HistorySearch()
{
}

void HistorySearch::search()
{
    bool found = false;

    if (!m_regExp.isEmpty()) {
        if (m_forwards) {
            found = search(m_startColumn, m_startLine, -1, m_emulation->lineCount() - 1) || search(0, 0, m_startColumn, m_startLine);
        } else {
            found = search(0, 0, m_startColumn, m_startLine) || search(m_startColumn, m_startLine, -1, m_emulation->lineCount() - 1);
        }

        if (found) {
            Q_EMIT matchFound(m_foundStartColumn, m_foundStartLine, m_foundEndColumn, m_foundEndLine);
        } else {
            Q_EMIT noMatchFound();
        }
    }

    deleteLater();
}

bool HistorySearch::search(int startColumn, int startLine, int endColumn, int endLine)
{
    qDebug() << "search from" << startColumn << "," << startLine << "to" << endColumn << "," << endLine;

    startLine = qMax(0, startLine);
    endLine = qMin(endLine, m_emulation->lineCount() - 1);
    int linesRead = 0;
    int linesToRead = endLine - startLine + 1;

    qDebug() << "linesToRead:" << linesToRead;

    // We read process history from (and including) startLine to (and including) endLine in
    // blocks of at most 10K lines so that we do not use unhealthy amounts of memory
    int blockSize;
    while ((blockSize = qMin(10000, linesToRead - linesRead)) > 0) {
        QString string;
        QTextStream searchStream(&string);
        PlainTextDecoder decoder;
        decoder.begin(&searchStream);
        decoder.setRecordLinePositions(true);

        // Calculate lines to read and read them
        int blockStartLine = m_forwards ? startLine + linesRead : endLine - linesRead - blockSize + 1;
        int chunkEndLine = blockStartLine + blockSize - 1;
        m_emulation->writeToStream(&decoder, blockStartLine, chunkEndLine);

        const int firstPosition = blockStartLine == startLine ? decoder.textPosition(0, startColumn) : 0;
        const int endPosition = chunkEndLine == endLine && endColumn >= 0
            ? decoder.textPosition(chunkEndLine - blockStartLine, endColumn) : string.size();
        int matchStart;
        if (m_forwards) {
            matchStart = m_regExp.indexIn(string, firstPosition);
            if (matchStart >= endPosition)
                matchStart = -1;
        } else {
            matchStart = m_regExp.lastIndexIn(string, endPosition - 1);
            if (matchStart < firstPosition)
                matchStart = -1;
        }

        if (matchStart > -1) {
            int matchEnd = matchStart + m_regExp.matchedLength() - 1;
            qDebug() << "Found in string from" << matchStart << "to" << matchEnd;

            const QPoint firstCell = decoder.cellPositions().value(matchStart);
            const QPoint lastCell = decoder.cellEndPositions().value(matchEnd);
            m_foundStartColumn = firstCell.x();
            m_foundStartLine = firstCell.y() + blockStartLine;
            m_foundEndColumn = lastCell.x();
            m_foundEndLine = lastCell.y() + blockStartLine;

            qDebug() << "m_foundStartColumn" << m_foundStartColumn << "m_foundStartLine" << m_foundEndLine << "m_foundEndColumn" << m_foundEndColumn
                     << "m_foundEndLine" << m_foundEndLine;

            return true;
        }

        linesRead += blockSize;
    }

    qDebug() << "Not found";
    return false;
}

int HistorySearch::findLineNumberInString(QList<int> linePositions, int position)
{
    int lineNum = 0;
    while (lineNum + 1 < linePositions.size() && linePositions[lineNum + 1] <= position)
        lineNum++;

    return lineNum;
}
