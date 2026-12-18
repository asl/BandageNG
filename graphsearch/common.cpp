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

#include "common.h"

#include "graphsearch/graphsearch.h"
#include "graphsearch/hit.h"
#include "graphsearch/queries.h"
#include "graph/assemblygraph.h"
#include "graph/orientednode.h"
#include "io/fileutils.h"
#include "program/globals.h"
#include "program/settings.h"

#include <QFile>
#include <QTextStream>

#include <algorithm>

namespace search {

QString nodeNameFromFastaLabel(const QString &nodeString) {
    QStringList nodeStringParts = nodeString.split("_");

    // The node string format should look like this:
    // NODE_nodename_length_123_cov_1.23
    if (nodeStringParts.size() < 6)
        return "";

    if (nodeStringParts.size() == 6)
        return nodeStringParts[1];

    // More than 6 parts means underscores in the node name (common in Trinity).
    int underscoreCount = nodeStringParts.size() - 6;
    QString nodeName;
    for (int i = 0; i <= underscoreCount; ++i) {
        nodeName += nodeStringParts[1 + i];
        if (i < underscoreCount)
            nodeName += "_";
    }

    return nodeName;
}

void writeFastaQueries(QFile &file, const Queries &queries,
                       QuerySequenceType sequenceType) {
    QTextStream out(&file);
    for (const auto *query : queries.queries()) {
        if (query->getSequenceType() != sequenceType)
            continue;

        out << '>' << query->getName() << '\n'
            << query->getSequence()
            << '\n';
    }
}

void writeFastaQueries(QFile &file, const Queries &queries) {
    QTextStream out(&file);
    for (const auto *query : queries.queries()) {
        out << '>' << query->getName() << '\n'
            << query->getSequence()
            << '\n';
    }
}

bandage::Expected<int> loadFastaQueries(GraphSearch &search, const QString &path) {
    int queriesBefore = int(search.getQueryCount());

    std::vector<QString> queryNames;
    std::vector<QByteArray> querySequences;
    if (!utils::readFastxFile(path, queryNames, querySequences)) {
        return searchTextError("Load queries",
                               ("Failed to parse FASTA file: " + path).toStdString());
    }

    for (size_t i = 0; i < queryNames.size(); ++i) {
        // Only the part of the query name up to the first space.
        QStringList queryNameParts = queryNames[i].split(" ");
        QString queryName;
        if (!queryNameParts.empty())
            queryName = GraphSearch::cleanQueryName(queryNameParts[0]);

        search.addQuery(new Query(queryName, querySequences[i]));
    }

    return int(search.getQueryCount()) - queriesBefore;
}

bool hitPassesFilters(Query *query,
                      double percentIdentity, int alignmentLength,
                      int queryStart, int queryEnd,
                      SciNot eValue, double bitScore,
                      HitFilterFlags flags) {
    if ((flags & FilterIdentity) &&
        g_settings->identityFilter.on &&
        percentIdentity < g_settings->identityFilter)
        return false;

    if ((flags & FilterEvalue) &&
        g_settings->evalueFilter.on &&
        eValue > g_settings->evalueFilter)
        return false;

    if ((flags & FilterBitScore) &&
        g_settings->bitScoreFilter.on &&
        bitScore < g_settings->bitScoreFilter)
        return false;

    if ((flags & FilterAlignmentLength) &&
        g_settings->alignmentLengthFilter.on &&
        alignmentLength < g_settings->alignmentLengthFilter)
        return false;

    if ((flags & FilterQueryCoverage) && g_settings->queryCoverageFilter.on) {
        double hitCoveragePercentage =
                100.0 * Hit::getQueryCoverageFraction(query, queryStart, queryEnd);
        if (hitCoveragePercentage < g_settings->queryCoverageFilter)
            return false;
    }

    return true;
}

bool writeThreeFrameAaFasta(QTextStream &out, const AssemblyGraph &graph,
                            bool includePaths,
                            const std::function<bool()> &cancelled) {
    for (OrientedNode node : graph.oriented_nodes()) {
        if (cancelled && cancelled())
            return false;
        for (unsigned shift = 0; shift < 3; ++shift)
            out << node.getAAFasta(shift, true, false, false);
    }
    if (cancelled && cancelled())
        return false;

    if (includePaths) {
        std::string key;
        for (auto it = graph.m_deBruijnGraphPaths.begin();
             it != graph.m_deBruijnGraphPaths.end(); ++it) {
            if (cancelled && cancelled())
                return false;

            it.key(key);
            for (unsigned shift = 0; shift < 3; ++shift)
                out << it.value().getAAFasta(shift, key.c_str());
        }
    }

    return true;
}

std::pair<NodeHits, PathHits>
buildHitsFromBlastTabular(const QString &output, Queries &queries,
                          TabularSubjectMode mode) {
    NodeHits nodeHits;
    PathHits pathHits;

    for (const auto &hitString : output.split("\n", Qt::SkipEmptyParts)) {
        QStringList alignmentParts = hitString.split('\t');
        if (alignmentParts.size() < 12)
            continue;

        QString queryName = alignmentParts[0];
        QString nodeLabel = alignmentParts[1];
        double percentIdentity = alignmentParts[2].toDouble();
        int alignmentLength = alignmentParts[3].toInt();
        int numberMismatches = alignmentParts[4].toInt();
        int numberGapOpens = alignmentParts[5].toInt();
        // Tabular blastx-style rows report query positions on the forward
        // sequence but in alignment order, so reverse-frame hits arrive with
        // qstart > qend. Those are already the covered interval, not
        // RC-remapped coordinates — only the order needs fixing.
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

        if (!hitPassesFilters(query, percentIdentity, alignmentLength,
                              queryStart, queryEnd, eValue, bitScore))
            continue;

        QString pathKey = nodeLabel;
        unsigned shift = 0;
        if (mode == TabularSubjectMode::TranslatedFrame) {
            bool frameOk = false;
            shift = nodeLabel.last(1).toUInt(&frameOk);
            if (!frameOk || shift > 2)
                continue;
            pathKey = nodeLabel.chopped(2);
        }

        auto signedName = nodeNameFromFastaLabel(pathKey).toStdString();
        auto nodeIt = g_assemblyGraph->m_deBruijnGraphNodes.find(signedName);
        if (nodeIt != g_assemblyGraph->m_deBruijnGraphNodes.end()) {
            // Only save hits that are on forward strands.
            if (nodeStart > nodeEnd)
                continue;

            int hitNodeStart = nodeStart;
            int hitNodeEnd = nodeEnd;
            if (mode == TabularSubjectMode::TranslatedFrame) {
                const auto [nucleotideStart, nucleotideEnd] =
                        proteinHitToNucleotide(nodeStart, nodeEnd, shift);
                hitNodeStart = nucleotideStart;
                hitNodeEnd = nucleotideEnd;
            }

            nodeHits.emplace_back(query,
                                  new Hit(query, orientationOf(signedName, nodeIt.value()),
                                          percentIdentity, alignmentLength,
                                          numberMismatches, numberGapOpens,
                                          queryStart, queryEnd,
                                          hitNodeStart, hitNodeEnd,
                                          eValue, bitScore));
        }

        auto pathIt = g_assemblyGraph->m_deBruijnGraphPaths.find(pathKey.toStdString());
        if (pathIt != g_assemblyGraph->m_deBruijnGraphPaths.end()) {
            int hitPathStart = nodeStart;
            int hitPathEnd = nodeEnd;
            if (mode == TabularSubjectMode::TranslatedFrame) {
                const auto [nucleotideStart, nucleotideEnd] =
                        proteinHitToNucleotide(nodeStart, nodeEnd, shift);
                hitPathStart = nucleotideStart;
                hitPathEnd = nucleotideEnd;
            }

            pathHits.emplace_back(query, &pathIt.value(),
                                  Path::MappingRange{queryStart, queryEnd,
                                                     hitPathStart, hitPathEnd});
        }
    }

    return {nodeHits, pathHits};
}

} // namespace search
