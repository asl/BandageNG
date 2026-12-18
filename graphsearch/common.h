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

#pragma once

#include "graphsearch/hits.h"
#include "graphsearch/query.h"
#include "program/error.h"
#include "program/scinot.h"

#include <functional>
#include <string>
#include <utility>

#include <QString>

class AssemblyGraph;
class QFile;
class QTextStream;

namespace search {

class GraphSearch;
class Queries;

inline bandage::Error searchTextError(std::string title, std::string message) {
    return bandage::make_error<bandage::TextError>(std::move(title),
                                                   std::move(message));
}

// Parse NODE_<name>_length_<n>_cov_<d> (underscores allowed in <name>).
QString nodeNameFromFastaLabel(const QString &nodeString);

void writeFastaQueries(QFile &file, const Queries &queries,
                       QuerySequenceType sequenceType);
void writeFastaQueries(QFile &file, const Queries &queries);

// Returns queries added. On parse failure returns TextError.
bandage::Expected<int> loadFastaQueries(GraphSearch &search, const QString &path);

enum HitFilterFlag : unsigned {
    FilterIdentity = 1u << 0,
    FilterEvalue = 1u << 1,
    FilterBitScore = 1u << 2,
    FilterAlignmentLength = 1u << 3,
    FilterQueryCoverage = 1u << 4,
};
using HitFilterFlags = unsigned;

constexpr HitFilterFlags AllHitFilters =
        FilterIdentity | FilterEvalue | FilterBitScore |
        FilterAlignmentLength | FilterQueryCoverage;

bool hitPassesFilters(Query *query,
                      double percentIdentity, int alignmentLength,
                      int queryStart, int queryEnd,
                      SciNot eValue, double bitScore,
                      HitFilterFlags flags = AllHitFilters);

// Emits 3-frame AA FASTA for oriented nodes and, when includePaths, GFA paths.
// Returns false if cancelled mid-write.
bool writeThreeFrameAaFasta(QTextStream &out, const AssemblyGraph &graph,
                            bool includePaths,
                            const std::function<bool()> &cancelled = {});

enum class TabularSubjectMode {
    Nucleotide,      // BLAST: subject label is the node/path FASTA header
    TranslatedFrame, // DIAMOND/MMseqs2: subject label ends with /N frame suffix
};

std::pair<NodeHits, PathHits>
buildHitsFromBlastTabular(const QString &output, Queries &queries,
                          TabularSubjectMode mode);

} // namespace search
