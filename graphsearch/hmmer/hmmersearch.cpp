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


#include "hmmersearch.h"

#include "graph/debruijnnode.h"
#include "graphsearch/common.h"
#include "graphsearch/hit.h"
#include "graphsearch/query.h"
#include "program/globals.h"
#include "program/settings.h"

#include "graph/assemblygraph.h"
#include "io/fileutils.h"
#include "seq/sequence.hpp"

#include <QDir>
#include <QRegularExpression>
#include <QProcess>
#include <QTemporaryFile>

#include <cmath>

using namespace search;

HmmerSearch::HmmerSearch(const QDir &workDir, QObject *parent)
        : GraphSearch(workDir, parent) {}

bandage::Error HmmerSearch::findTools() {
    if (!findProgram("nhmmer", &m_nhmmerCommand))
        return searchTextError("HMMER", "The program nhmmer was not found.");

    if (!findProgram("hmmsearch", &m_hmmerCommand))
        return searchTextError("HMMER", "The program hmmsearch was not found.");

    return bandage::Error::success();
}

bandage::Error HmmerSearch::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    if (m_buildDb)
        return searchTextError("HMMER database", "Building is already in progress");

    m_cancelBuildDatabase = false;

    {
        QFile file(temporaryDir().filePath("all_nodes.fna"));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
            return searchTextError("HMMER database",
                                   ("Failed to open: " + file.fileName()).toStdString());

        QTextStream out(&file);
        // nhmmer alphabet detection has a bug (https://github.com/tseemann/barrnap/issues/54)
        // in order to mitigate this, emit the largest (=more diverse) node first
        DeBruijnNode *longest = nullptr;
        size_t length = 0;
        for (DeBruijnNode *node : graph.nodes()) {
            if (!node->sequenceIsMissing() && node->getLength() > length) {
                length = node->getLength();
                longest = node;
            }
        }

        if (!longest)
            return searchTextError("HMMER database",
                                   "Cannot build the hmmer input set as this graph contains no sequences");

        const OrientedNode first(longest, false);
        out << first.getFasta(true, false, false);

        for (OrientedNode node : graph.oriented_nodes()) {
            if (m_cancelBuildDatabase)
                break;
            if (node == first)
                continue;
            out << node.getFasta(true, false, false);
        }
        if (m_cancelBuildDatabase)
            return searchTextError("HMMER database", "Build cancelled.");

        if (includePaths) {
            std::string key;
            for (auto it = graph.m_deBruijnGraphPaths.begin(); it != graph.m_deBruijnGraphPaths.end(); ++it) {
                if (m_cancelBuildDatabase)
                    return searchTextError("HMMER database", "Build cancelled.");

                it.key(key);
                out << it.value().getFasta(key.c_str());
            }
        }
    }

    // No need to perform empty checks for AAs as they all are handled above
    {
        QFile file(temporaryDir().filePath("all_nodes.faa"));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
            return searchTextError("HMMER database",
                                   ("Failed to open: " + file.fileName()).toStdString());

        QTextStream out(&file);
        if (!writeThreeFrameAaFasta(out, graph, includePaths,
                                    [this] { return m_cancelBuildDatabase; }))
            return searchTextError("HMMER database", "Build cancelled.");
    }

    return bandage::Error::success();
}

bandage::Error HmmerSearch::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

static void writeQueryFile(QFile *file,
                           const Queries &queries,
                           search::QuerySequenceType sequenceType) {
    QTextStream out(file);
    for (const auto *query: queries.queries()) {
        if (query->getSequenceType() != sequenceType)
            continue;

        out << query->getAuxData()
            << "//\n";
    }
}

static std::pair<NodeHits, PathHits>
buildHitsFromTblOut(QString hmmerOutput, Queries &queries);
static std::pair<NodeHits, PathHits>
buildHitsFromDomTblOut(QString hmmerOutput, Queries &queries);

bandage::Error HmmerSearch::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    m_cancelSearch = false;

    NodeHits nnodeHits; PathHits npathHits;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        auto maybeOutput = doOneSearch(NUCLEOTIDE, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        std::tie(nnodeHits, npathHits) = buildHitsFromTblOut(*maybeOutput, queries);
        queries.addNodeHits(nnodeHits);
    }

    NodeHits pnodeHits; PathHits ppathHits;
    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        auto maybeOutput = doOneSearch(PROTEIN, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        std::tie(pnodeHits, ppathHits) = buildHitsFromDomTblOut(*maybeOutput, queries);
        queries.addNodeHits(pnodeHits);
    }

    queries.findQueryPaths();
    queries.addPathHits(npathHits);
    queries.addPathHits(ppathHits);
    queries.searchOccurred();

    return bandage::Error::success();
}

bandage::Expected<QString> HmmerSearch::doOneSearch(search::QuerySequenceType sequenceType,
                                                    Queries &queries, QString extraParameters) {
    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return searchTextError("HMMER search", "Search is already in progress");

    QTemporaryFile tmpQueryFile(temporaryDir().filePath("queries.XXXXXX.hmm"));
    if (!tmpQueryFile.open())
        return searchTextError("HMMER search", "Failed to create temporary query file");

    writeQueryFile(&tmpQueryFile, queries, sequenceType);
    tmpQueryFile.flush();

    QTemporaryFile tmpOutFile(temporaryDir().filePath("hits.XXXXXX.tblout"));
    if (!tmpOutFile.open())
        return searchTextError("HMMER search", "Failed to create temporary output file");

    tmpOutFile.setAutoRemove(false);

    QStringList hmmerOptions;
    hmmerOptions << (sequenceType == search::PROTEIN ? "--domtblout" : "--tblout") << tmpOutFile.fileName()
                 << extraParameters.split(" ", Qt::SkipEmptyParts)
                 << tmpQueryFile.fileName()
                 << temporaryDir().filePath(sequenceType == search::PROTEIN ?
                                            "all_nodes.faa" : "all_nodes.fna");

    m_cancelSearch = false;
    m_doSearch = new QProcess();
    m_doSearch->start(sequenceType == search::PROTEIN ?
                      m_hmmerCommand : m_nhmmerCommand, hmmerOptions);

    bool finished = m_doSearch->waitForFinished(-1);

    if (m_doSearch->exitCode() != 0 || !finished) {
        bandage::Error err = m_cancelSearch
                ? searchTextError("HMMER search", "HMMER search cancelled.")
                : [&] {
                      QString stdErr = m_doSearch->readAllStandardError();
                      QString message = "There was a problem running the HMMER search";
                      message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
                      return searchTextError("HMMER search", message.toStdString());
                  }();

        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        return err;
    }

    QString hmmerOutput = tmpOutFile.readAll();
    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    if (m_cancelSearch)
        return searchTextError("HMMER search", "HMMER search cancelled");

    return hmmerOutput;
}

bandage::Error HmmerSearch::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                              bool includePaths,
                                              QString extraParameters) {
    cleanUp();

    if (auto E = buildDatabase(graph, includePaths))
        return E;

    if (auto loaded = loadQueriesFromFile(queriesFilename); !loaded)
        return loaded.takeError();

    return doSearch(queries(), extraParameters);
}

bandage::Expected<int> HmmerSearch::loadQueriesFromFile(QString fullFileName) {
    if (auto E = findTools())
        return E;

    int queriesBefore = int(getQueryCount());

    std::vector<QString> queryNames;
    std::vector<QByteArray> querySequences;
    std::vector<unsigned> queryLengths;
    std::vector<bool> queryProtHmms;
    if (!utils::readHmmFile(fullFileName,
                            queryNames, queryLengths, querySequences, queryProtHmms)) {
        return searchTextError("Load queries",
                               ("Failed to parse HMM file: " + fullFileName).toStdString());
    }

    for (size_t i = 0; i < queryNames.size(); ++i)
        addQuery(new Query(cleanQueryName(queryNames[i]),
                           QString(queryLengths[i],
                                   queryProtHmms[i] ? 'F' : 'N'),
                           querySequences[i]));

    return int(getQueryCount()) - queriesBefore;
}

void HmmerSearch::cancelDatabaseBuild() {
    m_cancelBuildDatabase = true;
    if (m_buildDb)
        m_buildDb->kill();
}

void HmmerSearch::cancelSearch() {
    if (!m_doSearch)
        return;

    m_cancelSearch = true;
    if (m_doSearch)
        m_doSearch->kill();
}

static std::pair<NodeHits, PathHits>
buildHitsFromTblOut(QString hmmerOutput,
                    Queries &queries) {
    NodeHits nodeHits; PathHits pathHits;

    for (const auto &hitString : hmmerOutput.split('\n', Qt::SkipEmptyParts)) {
        if (hitString.startsWith('#'))
            continue;

        QStringList alignmentParts = hitString.split(' ', Qt::SkipEmptyParts);
        if (alignmentParts.size() < 16)
            continue;

        QString nodeLabel = alignmentParts[0];
        QString queryName = alignmentParts[2];

        int queryStart = alignmentParts[4].toInt();
        int queryEnd = alignmentParts[5].toInt();

        int nodeStart = alignmentParts[6].toInt();
        int nodeEnd = alignmentParts[7].toInt();

        int alignmentLength = nodeEnd - nodeStart + 1;

        SciNot eValue(alignmentParts[12]);
        double bitScore = alignmentParts[13].toDouble();

        Query *query = queries.getQueryFromName(queryName);
        if (query == nullptr)
            continue;

        // Check the user-defined filters.
        if (g_settings->evalueFilter.on &&
            eValue > g_settings->evalueFilter)
            continue;

        if (g_settings->bitScoreFilter.on &&
            bitScore < g_settings->bitScoreFilter)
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
            // Only save hits that are on forward strands.
            if (nodeStart > nodeEnd)
                continue;

            nodeHits.emplace_back(query,
                                  new Hit(query, orientationOf(signedName, nodeIt.value()),
                                          -1, alignmentLength,
                                          -1, -1,
                                          queryStart, queryEnd,
                                          nodeStart, nodeEnd,
                                          eValue, bitScore));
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

static std::pair<NodeHits, PathHits>
buildHitsFromDomTblOut(QString hmmerOutput,
                       Queries &queries) {
    NodeHits nodeHits; PathHits pathHits;

    for (const auto &hitString : hmmerOutput.split("\n", Qt::SkipEmptyParts)) {
        if (hitString.startsWith('#'))
            continue;

        QStringList alignmentParts = hitString.split(' ', Qt::SkipEmptyParts);
        if (alignmentParts.size() < 23)
            continue;

        QString nodeLabel = alignmentParts[0];
        QString queryName = alignmentParts[3];

        int queryStart = alignmentParts[15].toInt();
        int queryEnd = alignmentParts[16].toInt();

        int nodeStart = alignmentParts[17].toInt();
        int nodeEnd = alignmentParts[18].toInt();

        int alignmentLength = nodeEnd - nodeStart + 1;

        SciNot eValue(alignmentParts[6]);
        double bitScore = alignmentParts[7].toDouble();

        Query *query = queries.getQueryFromName(queryName);
        if (query == nullptr)
            continue;

        // Check the user-defined filters.
        if (g_settings->evalueFilter.on &&
            eValue > g_settings->evalueFilter)
            continue;

        if (g_settings->bitScoreFilter.on &&
            bitScore < g_settings->bitScoreFilter)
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
            // Only save hits that are on forward strands.
            if (nodeStart > nodeEnd)
                continue;

            bool ok = false;
            unsigned shift = nodeLabel.last(1).toInt(&ok);
            if (!ok || shift > 2)
                continue;

            const auto [nucleotideStart, nucleotideEnd] =
                    proteinHitToNucleotide(nodeStart, nodeEnd, shift);

            nodeHits.emplace_back(query,
                                  new Hit(query, orientationOf(signedName, nodeIt.value()),
                                          -1, alignmentLength,
                                          -1, -1,
                                          queryStart, queryEnd,
                                          nucleotideStart, nucleotideEnd,
                                          eValue, bitScore));
        }

        auto pathIt = g_assemblyGraph->m_deBruijnGraphPaths.find(nodeLabel.chopped(2).toStdString());
        if (pathIt != g_assemblyGraph->m_deBruijnGraphPaths.end()) {
            bool ok = false;
            unsigned shift = nodeLabel.last(1).toInt(&ok);
            if (!ok || shift > 2)
                continue;

            const auto [nucleotideStart, nucleotideEnd] =
                    proteinHitToNucleotide(nodeStart, nodeEnd, shift);

            pathHits.emplace_back(query, &pathIt.value(),
                                  Path::MappingRange{queryStart, queryEnd,
                                                     nucleotideStart, nucleotideEnd});
        }

    }

    return { nodeHits, pathHits };
}
