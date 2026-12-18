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


#include "diamondsearch.h"

#include "graphsearch/common.h"
#include "program/settings.h"

#include "graph/assemblygraph.h"
#include "program/globals.h"

#include <QDir>
#include <QProcess>
#include <QTemporaryFile>

using namespace search;

DiamondSearch::DiamondSearch(const QDir &workDir, QObject *parent)
  : GraphSearch(workDir, parent) {}

bandage::Error DiamondSearch::findTools() {
    if (!findProgram("diamond", &m_diamondCommand))
        return searchTextError("DIAMOND",
                               "The program diamond was not found.  Please install DIAMOND to use this feature.");

    return bandage::Error::success();
}

bandage::Error DiamondSearch::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    if (m_buildDb)
        return searchTextError("DIAMOND database", "Building is already in progress");

    m_cancelBuildDatabase = false;

    QFile file(temporaryDir().filePath("all_nodes.faa"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return searchTextError("DIAMOND database",
                               ("Failed to open: " + file.fileName()).toStdString());

    {
        QTextStream out(&file);
        if (!writeThreeFrameAaFasta(out, graph, includePaths,
                                    [this] { return m_cancelBuildDatabase; }))
            return searchTextError("DIAMOND database", "Build cancelled.");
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
        return searchTextError("DIAMOND database",
                               "Cannot build the DIAMOND database as this graph contains no sequences");

    QStringList makedbOptions;
    makedbOptions << "makedb" << "--in" << temporaryDir().filePath("all_nodes.faa")
                  << "-d" << temporaryDir().filePath("all_nodes");

    m_buildDb = new QProcess();
    m_buildDb->start(m_diamondCommand, makedbOptions);

    bool finished = m_buildDb->waitForFinished(-1);
    bandage::Error result = bandage::Error::success();
    if (m_buildDb->exitCode() != 0 || !finished) {
        QString stdErr = m_buildDb->readAllStandardError();
        QString message = "There was a problem building the DIAMOND database";
        message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
        result = searchTextError("DIAMOND database", message.toStdString());
    } else if (m_cancelBuildDatabase) {
        result = searchTextError("DIAMOND database", "Build cancelled.");
    }

    m_buildDb->deleteLater();
    m_buildDb = nullptr;

    return result;
}

bandage::Error DiamondSearch::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

bandage::Expected<QString> DiamondSearch::runOneDiamondSearch(QuerySequenceType sequenceType,
                                                              const Queries &queries,
                                                              const QString &extraParameters) {
    QTemporaryFile tmpFile(temporaryDir().filePath(sequenceType == NUCLEOTIDE ?
                                                   "nucl_queries.XXXXXX.fasta" : "prot_queries.XXXXXX.fasta"));
    if (!tmpFile.open())
        return searchTextError("DIAMOND search", "Failed to create temporary query file");

    writeFastaQueries(tmpFile, queries, sequenceType);
    tmpFile.flush();

    QStringList diamondOptions;
    diamondOptions << (sequenceType == NUCLEOTIDE ? "blastx" : "blastp")
                   << "--query" << tmpFile.fileName()
                   << "--db" << temporaryDir().filePath("all_nodes")
                   << "--outfmt" << "6";
    diamondOptions << extraParameters.split(" ", Qt::SkipEmptyParts);

    m_doSearch = new QProcess();
    m_doSearch->start(m_diamondCommand, diamondOptions);

    bool finished = m_doSearch->waitForFinished(-1);
    if (m_doSearch->exitCode() != 0 || !finished) {
        bandage::Error err = m_cancelSearch
                ? searchTextError("DIAMOND search", "DIAMOND search cancelled.")
                : [&] {
                      QString stdErr = m_doSearch->readAllStandardError();
                      QString message = "There was a problem running the DIAMOND search";
                      message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
                      return searchTextError("DIAMOND search", message.toStdString());
                  }();
        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        return err;
    }

    QString diamondOutput = m_doSearch->readAllStandardOutput();
    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    return diamondOutput;
}

bandage::Error DiamondSearch::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return searchTextError("DIAMOND search", "Search is already in progress");

    m_cancelSearch = false;

    QString diamondOutput;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneDiamondSearch(NUCLEOTIDE, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        diamondOutput += *maybeOutput;
    }

    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneDiamondSearch(PROTEIN, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        diamondOutput += *maybeOutput;
    }

    if (m_cancelSearch)
        return searchTextError("DIAMOND search", "DIAMOND search cancelled");

    // If the code got here, then the search completed successfully.
    auto [nodeHits, pathHits] =
            buildHitsFromBlastTabular(diamondOutput, queries, TabularSubjectMode::TranslatedFrame);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    return bandage::Error::success();
}

bandage::Error DiamondSearch::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                                bool includePaths,
                                                QString extraParameters) {
    cleanUp();

    if (auto E = buildDatabase(graph, includePaths))
        return E;

    if (auto loaded = loadQueriesFromFile(queriesFilename); !loaded)
        return loaded.takeError();

    return doSearch(queries(), extraParameters);
}

bandage::Expected<int> DiamondSearch::loadQueriesFromFile(QString fullFileName) {
    return loadFastaQueries(*this, fullFileName);
}

void DiamondSearch::cancelDatabaseBuild() {
    // Set the flag even before m_buildDb exists so the FASTA write loop can stop.
    m_cancelBuildDatabase = true;
    if (m_buildDb)
        m_buildDb->kill();
}

void DiamondSearch::cancelSearch() {
    if (!m_doSearch)
        return;

    m_cancelSearch = true;
    if (m_doSearch)
        m_doSearch->kill();
}
