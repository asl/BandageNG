// Copyright 2026 BandageNG Contributors
//
// This file is part of Bandage-NG.
//
// Bandage-NG is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// Bandage-NG is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with Bandage.  If not, see <http://www.gnu.org/licenses/>.

#pragma once

#include "program/llvm.h"

#include <QString>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct BandageGbzSession;

namespace io {

struct GbzPathInfo {
    std::string sample;
    std::string contig;
    uint32_t haplotype = 0;
    uint64_t fragment = 0;
    uint64_t lengthBp = 0;
    uint8_t isIndexed = 0; // 0 = unindexed DB path, 1 = queryable (in-memory or DB indexed), 2 = explicit reference

    std::string displayName() const;
    std::string panSnPrefix() const;
};

struct GbzSubgraphNode {
    uint64_t id = 0;
    std::string sequence;
    uint64_t hapCount = 1;
};

struct GbzSubgraphEdge {
    uint64_t fromId = 0;
    bool fromRev = false;
    uint64_t toId = 0;
    bool toRev = false;
};

struct GbzSubgraphWalkStep {
    uint64_t nodeId = 0;
    bool isRev = false;
};

struct GbzSubgraphWalk {
    std::string sample;
    std::string contig;
    uint32_t haplotype = 0;
    uint64_t seqStart = 0;
    uint64_t seqEnd = 0;
    bool hasCoords = false;
    bool isQueryPath = false;
    uint64_t weight = 1;
    std::vector<GbzSubgraphWalkStep> steps;
};

struct GbzSubgraph {
    std::vector<GbzSubgraphNode> nodes;
    std::vector<GbzSubgraphEdge> edges;
    std::vector<GbzSubgraphWalk> walks;
};

enum class GbzSnarlMode : uint32_t {
    None = 0,
    Contained = 1,
    Overlapping = 2
};

class GbzSession {
public:
    ~GbzSession();

    GbzSession(const GbzSession &) = delete;
    GbzSession &operator=(const GbzSession &) = delete;
    GbzSession(GbzSession &&other) noexcept;
    GbzSession &operator=(GbzSession &&other) noexcept;

    static bandage::Expected<std::shared_ptr<GbzSession>> open(const QString &fileName);

    static bool isGbzOrDbFile(const QString &fileName);
    static bool isGbzMagicFile(const QString &fileName);
    static bool isSqliteGbzBaseFile(const QString &fileName);

    [[nodiscard]] const QString &fileName() const { return m_fileName; }
    [[nodiscard]] bool isSqliteDb() const;
    [[nodiscard]] uint64_t totalNodes() const;
    [[nodiscard]] uint64_t totalPaths() const;

    bandage::Expected<std::vector<GbzPathInfo>> listPaths() const;

    bandage::Expected<GbzSubgraph> extractRegion(
        const std::string &sample,
        std::optional<uint32_t> haplotype,
        const std::string &contig,
        uint64_t startBp,
        uint64_t endBp,
        uint32_t contextBp = 1000,
        GbzSnarlMode snarlMode = GbzSnarlMode::None,
        uint64_t maxNodes = 500000) const;

    bandage::Expected<GbzSubgraph> extractNodes(
        const std::vector<uint64_t> &nodeIds,
        uint32_t contextBp = 1000,
        GbzSnarlMode snarlMode = GbzSnarlMode::None,
        uint64_t maxNodes = 500000) const;

    bandage::Expected<GbzSubgraph> extractEntire(uint64_t maxNodes = 200000) const;

    static bandage::Error createDbFromGbz(
        const QString &gbzPath,
        const QString &outDbPath,
        const std::string &referenceSamplesSpaceSep = {});

    static bandage::Error writeSyntheticTestGbz(
        const QString &outGbzPath,
        bool pggbHaplotypeOnly = false);

private:
    GbzSession(QString fileName, BandageGbzSession *raw);

    QString m_fileName;
    BandageGbzSession *m_raw = nullptr;
};

} // namespace io
