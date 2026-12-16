// Copyright 2026 Anton Korobeynikov

// This file is part of Bandage-NG

// Bandage is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// Bandage is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with Bandage.  If not, see <http://www.gnu.org/licenses/>.

#include "mmseqs2search.h"

#include "graphsearch/common.h"
#include "program/settings.h"

#include "graph/assemblygraph.h"
#include "program/globals.h"

#include <QDir>
#include <QProcess>
#include <QTemporaryFile>

using namespace search;

// The shortest nucleotide query MMseqs2 accepts.  Below it, easy-search runs
// extractframes on a query too short to translate, which kills the whole search
// with a nonzero exit code rather than reporting no hits.
static constexpr int MIN_NUCLEOTIDE_QUERY_LENGTH = 12;

// Reproduces DIAMOND's --outfmt 6 column layout.  The default format would
// report fident as a 0..1 fraction, which the percent-scale identityFilter
// cannot use.
static const char *const FORMAT_OUTPUT =
        "query,target,pident,alnlen,mismatch,gapopen,qstart,qend,tstart,tend,evalue,bits";

Mmseqs2Search::Mmseqs2Search(const QDir &workDir, QObject *parent)
  : GraphSearch(workDir, parent) {}

bool Mmseqs2Search::findTools() {
    if (!findProgram("mmseqs", &m_mmseqs2Command)) {
        m_lastError = "Error: The program mmseqs was not found.  Please install MMseqs2 to use this feature.";
        return false;
    }

    return true;
}

QString Mmseqs2Search::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    m_lastError = "";
    if (!findTools())
        return m_lastError;

    if (m_buildDb)
        return (m_lastError = "Building is already in progress");

    m_cancelBuildDatabase = false;

    QFile file(temporaryDir().filePath("all_nodes.faa"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return (m_lastError = "Failed to open: " + file.fileName());

    {
        QTextStream out(&file);
        if (!writeThreeFrameAaFasta(out, graph, includePaths,
                                    [this] { return m_cancelBuildDatabase; }))
            return (m_lastError = "Build cancelled.");
    }

    // Make sure the graph has sequences
    bool atLeastOneSequence = false;
    for (const auto *node : graph.m_deBruijnGraphNodes) {
        if (!node->sequenceIsMissing()) {
            atLeastOneSequence = true;
            break;
        }
    }

    if (!atLeastOneSequence)
        return (m_lastError = "Cannot build the MMseqs2 database as this graph contains no sequences");

    QString dbPath = temporaryDir().filePath("all_nodes");

    // The k-mer index is what makes repeated searches against one database fast,
    // which is the normal GUI flow.
    QStringList createdbOptions;
    createdbOptions << "createdb" << temporaryDir().filePath("all_nodes.faa") << dbPath;

    m_buildDb = new QProcess();
    m_buildDb->start(m_mmseqs2Command, createdbOptions);

    bool finished = m_buildDb->waitForFinished(-1);
    if (m_buildDb->exitCode() != 0 || !finished) {
        m_lastError = "There was a problem creating the MMseqs2 database";
        QString stdErr = m_buildDb->readAllStandardError();
        m_lastError += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;

        m_buildDb->deleteLater();
        m_buildDb = nullptr;

        return m_lastError;
    }

    QStringList createIndexOptions;
    createIndexOptions << "createindex" << dbPath << temporaryDir().path();

    m_buildDb->start(m_mmseqs2Command, createIndexOptions);

    finished = m_buildDb->waitForFinished(-1);
    if (m_buildDb->exitCode() != 0 || !finished) {
        m_lastError = "There was a problem indexing the MMseqs2 database";
        QString stdErr = m_buildDb->readAllStandardError();
        m_lastError += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;

        m_buildDb->deleteLater();
        m_buildDb = nullptr;

        return m_lastError;
    } else if (m_cancelBuildDatabase)
        m_lastError = "Build cancelled.";
    else
        m_lastError = "";

    m_buildDb->deleteLater();
    m_buildDb = nullptr;

    return m_lastError;
}

QString Mmseqs2Search::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

QString Mmseqs2Search::runOneMmseqs2Search(QuerySequenceType sequenceType,
                                           const Queries &queries,
                                           const QString &extraParameters,
                                           bool &success) {
    QTemporaryFile tmpFile(temporaryDir().filePath(sequenceType == NUCLEOTIDE ?
                                                   "nucl_queries.XXXXXX.fasta" : "prot_queries.XXXXXX.fasta"));
    if (!tmpFile.open()) {
        m_lastError = "Failed to create temporary query file";
        success = false;
        return "";
    }

    writeFastaQueries(tmpFile, queries, sequenceType);
    tmpFile.flush();

    QString outFilePath = tmpFile.fileName() + ".tsv";

    QStringList mmseqs2Options;
    mmseqs2Options << "easy-search" << tmpFile.fileName()
                   << temporaryDir().filePath("all_nodes")
                   << outFilePath
                   << temporaryDir().path()
                   << "--search-type" << (sequenceType == NUCLEOTIDE ? "2" : "1")
                   << "--format-output" << QString::fromLatin1(FORMAT_OUTPUT);

    // Mode 0 extracts ORFs with a fixed 30-codon floor that easy-search does not
    // expose, so shorter queries silently find nothing.
    if (sequenceType == NUCLEOTIDE)
        mmseqs2Options << "--translation-mode" << "1";

    mmseqs2Options << extraParameters.split(" ", Qt::SkipEmptyParts);

    m_doSearch = new QProcess();
    m_doSearch->start(m_mmseqs2Command, mmseqs2Options);

    bool finished = m_doSearch->waitForFinished(-1);
    if (m_doSearch->exitCode() != 0 || !finished) {
        if (m_cancelSearch) {
            m_lastError = "MMseqs2 search cancelled.";
        } else {
            m_lastError = "There was a problem running the MMseqs2 search";
            QString stdErr = m_doSearch->readAllStandardError();
            m_lastError += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
        }

        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        success = false;
        return m_lastError;
    }

    QFile outFile(outFilePath);
    if (!outFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_lastError = "Failed to open the MMseqs2 search output: " + outFilePath;
        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        success = false;
        return m_lastError;
    }

    QString mmseqs2Output = QString::fromUtf8(outFile.readAll());
    outFile.close();

    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    success = true;
    return mmseqs2Output;
}

QString Mmseqs2Search::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    m_lastError = "";
    if (!findTools())
        return m_lastError;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return (m_lastError = "Search is already in progress");

    m_cancelSearch = false;

    if (queries.getQueryCount(NUCLEOTIDE) > 0) {
        QStringList tooShort;
        for (const auto *query: queries.queries()) {
            if (query->getSequenceType() != NUCLEOTIDE)
                continue;

            if (int(query->getSequence().size()) < MIN_NUCLEOTIDE_QUERY_LENGTH)
                tooShort << query->getName();
        }

        if (!tooShort.isEmpty())
            return (m_lastError = "These MMseqs2 queries are too short to translate (" +
                    QString::number(MIN_NUCLEOTIDE_QUERY_LENGTH) + " nucleotides minimum): " +
                    tooShort.join(", "));
    }

    QString mmseqs2Output;
    bool success = false;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        mmseqs2Output += runOneMmseqs2Search(NUCLEOTIDE, queries, extraParameters, success);
        if (!success)
            return m_lastError;
    }

    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        mmseqs2Output += runOneMmseqs2Search(PROTEIN, queries, extraParameters, success);
        if (!success)
            return m_lastError;
    }

    if (m_cancelSearch)
        return (m_lastError = "MMseqs2 search cancelled");

    auto [nodeHits, pathHits] =
            buildHitsFromBlastTabular(mmseqs2Output, queries, TabularSubjectMode::TranslatedFrame);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    m_lastError = "";
    return m_lastError;
}

QString Mmseqs2Search::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                         bool includePaths,
                                         QString extraParameters) {
    cleanUp();

    QString maybeError = buildDatabase(graph, includePaths); // It is expected that buildDatabase will setup last error as well
    if (!maybeError.isEmpty())
        return maybeError;

    loadQueriesFromFile(queriesFilename);

    maybeError = doSearch(queries(), extraParameters);
    if (!maybeError.isEmpty())
        return maybeError;

    return "";
}

int Mmseqs2Search::loadQueriesFromFile(QString fullFileName) {
    m_lastError = "";
    return loadFastaQueries(*this, fullFileName, &m_lastError);
}

void Mmseqs2Search::cancelDatabaseBuild() {
    if (!m_buildDb)
        return;

    m_cancelBuildDatabase = true;
    if (m_buildDb)
        m_buildDb->kill();
}

void Mmseqs2Search::cancelSearch() {
    if (!m_doSearch)
        return;

    m_cancelSearch = true;
    if (m_doSearch)
        m_doSearch->kill();
}
