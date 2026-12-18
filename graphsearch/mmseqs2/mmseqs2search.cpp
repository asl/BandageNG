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

bandage::Error Mmseqs2Search::findTools() {
    if (!findProgram("mmseqs", &m_mmseqs2Command))
        return searchTextError("MMseqs2",
                               "The program mmseqs was not found.  Please install MMseqs2 to use this feature.");

    return bandage::Error::success();
}

bandage::Error Mmseqs2Search::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    if (m_buildDb)
        return searchTextError("MMseqs2 database", "Building is already in progress");

    m_cancelBuildDatabase = false;

    QFile file(temporaryDir().filePath("all_nodes.faa"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return searchTextError("MMseqs2 database",
                               ("Failed to open: " + file.fileName()).toStdString());

    {
        QTextStream out(&file);
        if (!writeThreeFrameAaFasta(out, graph, includePaths,
                                    [this] { return m_cancelBuildDatabase; }))
            return searchTextError("MMseqs2 database", "Build cancelled.");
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
        return searchTextError("MMseqs2 database",
                               "Cannot build the MMseqs2 database as this graph contains no sequences");

    QString dbPath = temporaryDir().filePath("all_nodes");

    // The k-mer index is what makes repeated searches against one database fast,
    // which is the normal GUI flow.
    QStringList createdbOptions;
    createdbOptions << "createdb" << temporaryDir().filePath("all_nodes.faa") << dbPath;

    m_buildDb = new QProcess();
    m_buildDb->start(m_mmseqs2Command, createdbOptions);

    bool finished = m_buildDb->waitForFinished(-1);
    if (m_buildDb->exitCode() != 0 || !finished) {
        QString stdErr = m_buildDb->readAllStandardError();
        QString message = "There was a problem creating the MMseqs2 database";
        message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;

        m_buildDb->deleteLater();
        m_buildDb = nullptr;

        return searchTextError("MMseqs2 database", message.toStdString());
    }

    QStringList createIndexOptions;
    createIndexOptions << "createindex" << dbPath << temporaryDir().path();

    m_buildDb->start(m_mmseqs2Command, createIndexOptions);

    finished = m_buildDb->waitForFinished(-1);
    bandage::Error result = bandage::Error::success();
    if (m_buildDb->exitCode() != 0 || !finished) {
        QString stdErr = m_buildDb->readAllStandardError();
        QString message = "There was a problem indexing the MMseqs2 database";
        message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
        result = searchTextError("MMseqs2 database", message.toStdString());
    } else if (m_cancelBuildDatabase) {
        result = searchTextError("MMseqs2 database", "Build cancelled.");
    }

    m_buildDb->deleteLater();
    m_buildDb = nullptr;

    return result;
}

bandage::Error Mmseqs2Search::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

bandage::Expected<QString> Mmseqs2Search::runOneMmseqs2Search(QuerySequenceType sequenceType,
                                                              const Queries &queries,
                                                              const QString &extraParameters) {
    QTemporaryFile tmpFile(temporaryDir().filePath(sequenceType == NUCLEOTIDE ?
                                                   "nucl_queries.XXXXXX.fasta" : "prot_queries.XXXXXX.fasta"));
    if (!tmpFile.open())
        return searchTextError("MMseqs2 search", "Failed to create temporary query file");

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
        bandage::Error err = m_cancelSearch
                ? searchTextError("MMseqs2 search", "MMseqs2 search cancelled.")
                : [&] {
                      QString stdErr = m_doSearch->readAllStandardError();
                      QString message = "There was a problem running the MMseqs2 search";
                      message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
                      return searchTextError("MMseqs2 search", message.toStdString());
                  }();

        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        return err;
    }

    QFile outFile(outFilePath);
    if (!outFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        return searchTextError("MMseqs2 search",
                               ("Failed to open the MMseqs2 search output: " + outFilePath).toStdString());
    }

    QString mmseqs2Output = QString::fromUtf8(outFile.readAll());
    outFile.close();

    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    return mmseqs2Output;
}

bandage::Error Mmseqs2Search::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return searchTextError("MMseqs2 search", "Search is already in progress");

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
            return searchTextError(
                    "MMseqs2 search",
                    ("These MMseqs2 queries are too short to translate (" +
                     QString::number(MIN_NUCLEOTIDE_QUERY_LENGTH) +
                     " nucleotides minimum): " + tooShort.join(", ")).toStdString());
    }

    QString mmseqs2Output;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneMmseqs2Search(NUCLEOTIDE, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        mmseqs2Output += *maybeOutput;
    }

    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneMmseqs2Search(PROTEIN, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        mmseqs2Output += *maybeOutput;
    }

    if (m_cancelSearch)
        return searchTextError("MMseqs2 search", "MMseqs2 search cancelled");

    auto [nodeHits, pathHits] =
            buildHitsFromBlastTabular(mmseqs2Output, queries, TabularSubjectMode::TranslatedFrame);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    return bandage::Error::success();
}

bandage::Error Mmseqs2Search::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                                bool includePaths,
                                                QString extraParameters) {
    cleanUp();

    if (auto E = buildDatabase(graph, includePaths))
        return E;

    if (auto loaded = loadQueriesFromFile(queriesFilename); !loaded)
        return loaded.takeError();

    return doSearch(queries(), extraParameters);
}

bandage::Expected<int> Mmseqs2Search::loadQueriesFromFile(QString fullFileName) {
    return loadFastaQueries(*this, fullFileName);
}

void Mmseqs2Search::cancelDatabaseBuild() {
    // Set the flag even before m_buildDb exists so the FASTA write loop can stop.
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
