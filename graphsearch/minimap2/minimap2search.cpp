// Copyright 2022 Anton Korobeynikov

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


#include "minimap2search.h"

#include "graphsearch/common.h"
#include "graphsearch/graphsearch.h"
#include "graphsearch/hit.h"
#include "program/globals.h"
#include "program/settings.h"

#include "graph/assemblygraph.h"

#include <QDir>
#include <QProcess>
#include <QTemporaryFile>

using namespace search;

Minimap2Search::Minimap2Search(const QDir &workDir, QObject *parent)
        : GraphSearch(workDir, parent) {}

bandage::Error Minimap2Search::findTools() {
    if (!findProgram("minimap2", &m_minimap2Command))
        return searchTextError("Minimap2", "The program minimap2 was not found.");

    return bandage::Error::success();
}

bandage::Error Minimap2Search::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    if (m_buildDb)
        return searchTextError("Minimap2 database", "Building is already in progress");

    m_cancelBuildDatabase = false;

    QFile file(temporaryDir().filePath("all_nodes.fasta"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return searchTextError("Minimap2 database",
                               ("Failed to open: " + file.fileName()).toStdString());

    {
        QTextStream out(&file);
        for (OrientedNode node : graph.oriented_nodes()) {
            if (m_cancelBuildDatabase)
                break;
            out << node.getFasta(true, false, false);
        }
        if (m_cancelBuildDatabase)
            return searchTextError("Minimap2 database", "Build cancelled.");

        if (includePaths) {
            std::string key;
            for (auto it = graph.m_deBruijnGraphPaths.begin(); it != graph.m_deBruijnGraphPaths.end(); ++it) {
                if (m_cancelBuildDatabase)
                    return searchTextError("Minimap2 database", "Build cancelled.");

                it.key(key);
                out << it.value().getFasta(key.c_str());
            }
        }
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
        return searchTextError("Minimap2 database",
                               "Cannot build the Minimap2 database as this graph contains no sequences");

    return bandage::Error::success();
}

bandage::Error Minimap2Search::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

static std::pair<NodeHits, PathHits>
buildHitsFromPAF(const QString &PAF,
                 Queries &queries) {
    NodeHits nodeHits; PathHits pathHits;

    for (const auto &hitString : PAF.split("\n", Qt::SkipEmptyParts)) {
        QStringList alignmentParts = hitString.split('\t');
        if (alignmentParts.size() < 12)
            continue;

        QString queryName = alignmentParts[0];
        int queryStart = alignmentParts[2].toInt() + 1;
        int queryEnd = alignmentParts[3].toInt();
        bool strand = alignmentParts[4] == '+';

        QString nodeLabel = alignmentParts[5];
        int nodeStart = alignmentParts[7].toInt() + 1;
        int nodeEnd = alignmentParts[8].toInt();

        int alignmentLength = alignmentParts[10].toInt();

        Query *query = queries.getQueryFromName(queryName);
        if (query == nullptr)
            continue;

        if (g_settings->alignmentLengthFilter.on &&
            alignmentLength < g_settings->alignmentLengthFilter)
            continue;

        if (g_settings->queryCoverageFilter.on) {
            double hitCoveragePercentage = 100.0 * Hit::getQueryCoverageFraction(query,
                                                                                 queryStart, queryEnd);
            if (hitCoveragePercentage < g_settings->queryCoverageFilter)
                continue;
        }

        const std::string signedName = nodeNameFromFastaLabel(nodeLabel).toStdString();
        auto nodeIt = g_assemblyGraph->m_deBruijnGraphNodes.find(signedName);
        if (nodeIt != g_assemblyGraph->m_deBruijnGraphNodes.end()) {
            if (!strand)
                continue;

            nodeHits.emplace_back(query,
                                  new Hit(query, orientationOf(signedName, nodeIt.value()),
                                          -1, alignmentLength,
                                          -1, -1,
                                          queryStart, queryEnd,
                                          nodeStart, nodeEnd, 0, 0));
        }

        auto pathIt = g_assemblyGraph->m_deBruijnGraphPaths.find(nodeLabel.toStdString());
        if (pathIt != g_assemblyGraph->m_deBruijnGraphPaths.end()) {
            pathHits.emplace_back(query, &pathIt.value(),
                                  Path::MappingRange{queryStart, queryEnd,
                                                     nodeStart, nodeEnd});
        }

    }

    return { nodeHits, pathHits };
}

bandage::Error Minimap2Search::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return searchTextError("Minimap2 search", "Search is already in progress");

    for (const auto *query: queries.queries()) {
        if (query->getSequenceType() != search::NUCLEOTIDE)
            return searchTextError(
                    "Minimap2 search",
                    ("Cannot handle non-nucleotide query: " + query->getName() +
                     ". Remove it and retry search.").toStdString());
    }

    QTemporaryFile tmpFile(temporaryDir().filePath("queries.XXXXXX.fasta"));
    if (!tmpFile.open())
        return searchTextError("Minimap2 search", "Failed to create temporary query file");

    writeFastaQueries(tmpFile, queries);
    tmpFile.flush();

    QStringList minimap2Options;
    minimap2Options << extraParameters.split(" ", Qt::SkipEmptyParts)
                    << temporaryDir().filePath("all_nodes.fasta")
                    << tmpFile.fileName();

    m_cancelSearch = false;
    m_doSearch = new QProcess();
    m_doSearch->start(m_minimap2Command, minimap2Options);

    bool finished = m_doSearch->waitForFinished(-1);

    if (m_doSearch->exitCode() != 0 || !finished) {
        bandage::Error err = m_cancelSearch
                ? searchTextError("Minimap2 search", "Minimap2 search cancelled.")
                : [&] {
                      QString stdErr = m_doSearch->readAllStandardError();
                      QString message = "There was a problem running the Minimap2 search";
                      message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
                      return searchTextError("Minimap2 search", message.toStdString());
                  }();

        m_doSearch->deleteLater();
        m_doSearch = nullptr;

        return err;
    }

    QString minimap2Output = m_doSearch->readAllStandardOutput();
    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    if (m_cancelSearch)
        return searchTextError("Minimap2 search", "Minimap2 search cancelled");

    auto [nodeHits, pathHits] = buildHitsFromPAF(minimap2Output, queries);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    return bandage::Error::success();
}

bandage::Error Minimap2Search::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                                 bool includePaths,
                                                 QString extraParameters) {
    cleanUp();

    if (auto E = buildDatabase(graph, includePaths))
        return E;

    if (auto loaded = loadQueriesFromFile(queriesFilename); !loaded)
        return loaded.takeError();

    return doSearch(queries(), extraParameters);
}

bandage::Expected<int> Minimap2Search::loadQueriesFromFile(QString fullFileName) {
    return loadFastaQueries(*this, fullFileName);
}

void Minimap2Search::cancelDatabaseBuild() {
    // Minimap2 "build" is a FASTA write with no QProcess; still set the flag
    // so the write loop can stop.
    m_cancelBuildDatabase = true;
    if (m_buildDb)
        m_buildDb->kill();
}

void Minimap2Search::cancelSearch() {
    if (!m_doSearch)
        return;

    m_cancelSearch = true;
    if (m_doSearch)
        m_doSearch->kill();
}
