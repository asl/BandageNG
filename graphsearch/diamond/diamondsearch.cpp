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

#include "program/settings.h"

#include "graph/assemblygraph.h"
#include "graphsearch/query.h"
#include "io/fileutils.h"
#include "program/globals.h"

#include <QDir>
#include <QProcess>
#include <QTemporaryFile>

#include <algorithm>
#include <utility>

using namespace search;

DiamondSearch::DiamondSearch(const QDir &workDir, QObject *parent)
  : GraphSearch(workDir, parent) {}

bool DiamondSearch::findTools() {
    if (!findProgram("diamond", &m_diamondCommand)) {
        m_lastError = "Error: The program diamond was not found.  Please install DIAMOND to use this feature.";
        return false;
    }

    return true;
}

QString DiamondSearch::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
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
        for (OrientedNode node : graph.oriented_nodes()) {
            if (m_cancelBuildDatabase)
                break;
            for (unsigned shift = 0; shift < 3; ++shift)
                out << node.getAAFasta(shift, true, false, false);
        }
        if (m_cancelBuildDatabase)
            return (m_lastError = "Build cancelled.");

        if (includePaths) {
            std::string key;
            for (auto it = graph.m_deBruijnGraphPaths.begin(); it != graph.m_deBruijnGraphPaths.end(); ++it) {
                if (m_cancelBuildDatabase)
                    return (m_lastError = "Build cancelled.");

                it.key(key);
                for (unsigned shift = 0; shift < 3; ++shift)
                    out << it.value().getAAFasta(shift, key.c_str());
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
        return (m_lastError = "Cannot build the DIAMOND database as this graph contains no sequences");

    QStringList makedbOptions;
    makedbOptions << "makedb" << "--in" << temporaryDir().filePath("all_nodes.faa")
                  << "-d" << temporaryDir().filePath("all_nodes");

    m_buildDb = new QProcess();
    m_buildDb->start(m_diamondCommand, makedbOptions);

    bool finished = m_buildDb->waitForFinished(-1);
    if (m_buildDb->exitCode() != 0 || !finished) {
        m_lastError = "There was a problem building the DIAMOND database";
        QString stdErr = m_buildDb->readAllStandardError();
        m_lastError += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
    } else if (m_cancelBuildDatabase)
        m_lastError = "Build cancelled.";
    else
        m_lastError = "";

    m_buildDb->deleteLater();
    m_buildDb = nullptr;

    return m_lastError;
}

QString DiamondSearch::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

static void writeQueryFile(QFile *file,
                           const Queries &queries,
                           QuerySequenceType sequenceType) {
    QTextStream out(file);
    for (const auto *query: queries.queries()) {
        if (query->getSequenceType() != sequenceType)
            continue;

        out << '>' << query->getName() << '\n'
            << query->getSequence()
            << '\n';
    }
}

QString DiamondSearch::runOneDiamondSearch(QuerySequenceType sequenceType,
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

    writeQueryFile(&tmpFile, queries, sequenceType);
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
        if (m_cancelSearch) {
            m_lastError = "DIAMOND search cancelled.";
        } else {
            m_lastError = "There was a problem running the DIAMOND search";
            QString stdErr = m_doSearch->readAllStandardError();
            m_lastError += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
        }
        m_doSearch->deleteLater();
        m_doSearch = nullptr;

        success = false;
        return m_lastError;
    }

    QString diamondOutput = m_doSearch->readAllStandardOutput();
    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    success = true;
    return diamondOutput;
}

static std::pair<NodeHits, PathHits>
buildHitsFromDiamondOutput(QString diamondOutput,
                           Queries &queries);

QString DiamondSearch::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    m_lastError = "";
    if (!findTools())
        return m_lastError;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return (m_lastError = "Search is already in progress");

    m_cancelSearch = false;

    QString diamondOutput;
    bool success = false;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        diamondOutput += runOneDiamondSearch(NUCLEOTIDE, queries, extraParameters, success);
        if (!success)
            return m_lastError;
    }

    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        diamondOutput += runOneDiamondSearch(PROTEIN, queries, extraParameters, success);
        if (!success)
            return m_lastError;
    }

    if (m_cancelSearch)
        return (m_lastError = "DIAMOND search cancelled");

    // If the code got here, then the search completed successfully.
    auto [nodeHits, pathHits] = buildHitsFromDiamondOutput(diamondOutput, queries);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    m_lastError = "";
    return m_lastError;
}

//This function carries out the entire DIAMOND search procedure automatically, without user input.
//It returns an error string which is empty if all goes well.
QString DiamondSearch::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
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

//This function returns the number of queries loaded from the FASTA file.
int DiamondSearch::loadQueriesFromFile(QString fullFileName) {
    m_lastError = "";
    int queriesBefore = int(getQueryCount());

    std::vector<QString> queryNames;
    std::vector<QByteArray> querySequences;
    if (!utils::readFastxFile(fullFileName, queryNames, querySequences)) {
        m_lastError = "Failed to parse FASTA file: " + fullFileName;
        return 0;
    }

    for (size_t i = 0; i < queryNames.size(); ++i) {
        //We only use the part of the query name up to the first space.
        QStringList queryNameParts = queryNames[i].split(" ");
        QString queryName;
        if (!queryNameParts.empty())
            queryName = cleanQueryName(queryNameParts[0]);

        addQuery(new Query(queryName, querySequences[i]));
    }

    int queriesAfter = int(getQueryCount());
    return queriesAfter - queriesBefore;
}

void DiamondSearch::cancelDatabaseBuild() {
    if (!m_buildDb)
        return;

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

// FIXME: Factor out common functionality
static QString getNodeNameFromString(const QString &nodeString) {
    QStringList nodeStringParts = nodeString.split("_");

    // The node string format should look like this:
    // NODE_nodename_length_123_cov_1.23
    if (nodeStringParts.size() < 6)
        return "";

    if (nodeStringParts.size() == 6)
        return nodeStringParts[1];

    // If the code got here, there are more than 6 parts.  This means there are
    // underscores in the node name (happens a lot with Trinity graphs).  So we
    // need to pull out the parts which constitute the name.
    int underscoreCount = nodeStringParts.size() - 6;
    QString nodeName = "";
    for (int i = 0; i <= underscoreCount; ++i) {
        nodeName += nodeStringParts[1+i];
        if (i < underscoreCount)
            nodeName += "_";
    }

    return nodeName;
}

// This function uses the contents of diamondOutput (the raw output from the
// DIAMOND search) to construct the Hit objects.
// It looks at the filters to possibly exclude hits which fail to meet user-
// defined thresholds.
static std::pair<NodeHits, PathHits>
buildHitsFromDiamondOutput(QString diamondOutput,
                           Queries &queries) {
    NodeHits nodeHits; PathHits pathHits;

    QStringList diamondHitList = diamondOutput.split("\n", Qt::SkipEmptyParts);

    for (const auto &hitString : diamondHitList) {
        QStringList alignmentParts = hitString.split('\t');

        if (alignmentParts.size() < 12)
            continue;

        QString queryName = alignmentParts[0];
        QString nodeLabel = alignmentParts[1];
        double percentIdentity = alignmentParts[2].toDouble();
        int alignmentLength = alignmentParts[3].toInt();
        int numberMismatches = alignmentParts[4].toInt();
        int numberGapOpens = alignmentParts[5].toInt();
        // blastx reports query positions on the forward sequence, but in
        // alignment order: reverse frames arrive with qstart > qend. Those are
        // still the covered bases (not RC-remapped), so only the order needs
        // fixing before coverage and path span are computed.
        int queryStart = alignmentParts[6].toInt();
        int queryEnd = alignmentParts[7].toInt();
        if (queryStart > queryEnd)
            std::swap(queryStart, queryEnd);

        int nodeStart = alignmentParts[8].toInt();
        int nodeEnd = alignmentParts[9].toInt();
        SciNot eValue(alignmentParts[10]);
        double bitScore = alignmentParts[11].toDouble();

        Query *query = queries.getQueryFromName(queryName);
        if (query == nullptr)
            continue;

        queryStart = std::clamp(queryStart, 1, int(query->getLength()));
        queryEnd = std::clamp(queryEnd, 1, int(query->getLength()));
        if (queryStart > queryEnd)
            continue;

        // Check the user-defined filters.
        if (g_settings->identityFilter.on &&
            percentIdentity < g_settings->identityFilter)
            continue;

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

        // The subject label carries the reading frame as a "/N" suffix, which
        // must be removed before the label can be matched against the graph.
        bool frameOk = false;
        unsigned shift = nodeLabel.last(1).toUInt(&frameOk);
        if (!frameOk || shift > 2)
            continue;

        const QString nodeLabelWithoutFrame = nodeLabel.chopped(2);

        auto signedName = getNodeNameFromString(nodeLabelWithoutFrame).toStdString();
        auto nodeIt = g_assemblyGraph->m_deBruijnGraphNodes.find(signedName);
        if (nodeIt != g_assemblyGraph->m_deBruijnGraphNodes.end()) {
            // Only save DIAMOND hits that are on forward strands.
            if (nodeStart > nodeEnd)
                continue;

            // The coordinates are in the translated subject, so convert them
            // back to nucleotide positions within the node.
            const int nucleotideStart = (nodeStart - 1) * 3 + shift + 1;
            const int nucleotideEnd = (nodeEnd - 1) * 3 + shift + 1;

            nodeHits.emplace_back(query,
                                  new Hit(query, orientationOf(signedName, nodeIt.value()),
                                          percentIdentity, alignmentLength,
                                          numberMismatches, numberGapOpens,
                                          queryStart, queryEnd,
                                          nucleotideStart, nucleotideEnd,
                                          eValue, bitScore));
        }

        auto pathIt = g_assemblyGraph->m_deBruijnGraphPaths.find(nodeLabelWithoutFrame.toStdString());
        if (pathIt != g_assemblyGraph->m_deBruijnGraphPaths.end()) {
            const int nucleotideStart = (nodeStart - 1) * 3 + shift + 1;
            const int nucleotideEnd = (nodeEnd - 1) * 3 + shift + 1;

            pathHits.emplace_back(query, &pathIt.value(),
                                  Path::MappingRange{queryStart, queryEnd,
                                                     nucleotideStart, nucleotideEnd});
        }
    }

    return { nodeHits, pathHits };
}