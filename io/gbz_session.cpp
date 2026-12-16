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

#include "gbz_session.h"
#include "gbz_ffi.h"

#include <QFile>
#include <QFileInfo>

#include <cstring>
#include <utility>

namespace io {

namespace {

std::string takeError(char *errPtr, const char *fallback) {
    if (!errPtr)
        return fallback;
    std::string msg(errPtr);
    bgz_string_free(errPtr);
    return msg.empty() ? std::string(fallback) : msg;
}

GbzSubgraph marshalSubgraph(BandageGbzSubgraph *raw) {
    GbzSubgraph out;
    if (!raw)
        return out;

    const size_t nCount = bgz_subgraph_node_count(raw);
    const BandageGbzNode *nPtr = bgz_subgraph_nodes(raw);
    out.nodes.reserve(nCount);
    for (size_t i = 0; i < nCount; ++i) {
        GbzSubgraphNode node;
        node.id = nPtr[i].id;
        if (nPtr[i].seq && nPtr[i].seq_len > 0)
            node.sequence.assign(nPtr[i].seq, nPtr[i].seq_len);
        node.hapCount = nPtr[i].hap_count;
        out.nodes.push_back(std::move(node));
    }

    const size_t eCount = bgz_subgraph_edge_count(raw);
    const BandageGbzEdge *ePtr = bgz_subgraph_edges(raw);
    out.edges.reserve(eCount);
    for (size_t i = 0; i < eCount; ++i) {
        out.edges.push_back(GbzSubgraphEdge{
            ePtr[i].from_id,
            ePtr[i].from_rev != 0,
            ePtr[i].to_id,
            ePtr[i].to_rev != 0
        });
    }

    const size_t wCount = bgz_subgraph_walk_count(raw);
    const BandageGbzWalk *wPtr = bgz_subgraph_walks(raw);
    const size_t sCount = bgz_subgraph_walk_step_count(raw);
    const BandageGbzWalkStep *sPtr = bgz_subgraph_walk_steps(raw);
    out.walks.reserve(wCount);
    for (size_t i = 0; i < wCount; ++i) {
        GbzSubgraphWalk w;
        if (wPtr[i].sample)
            w.sample = wPtr[i].sample;
        if (wPtr[i].contig)
            w.contig = wPtr[i].contig;
        w.haplotype = wPtr[i].haplotype;
        w.seqStart = wPtr[i].seq_start;
        w.seqEnd = wPtr[i].seq_end;
        w.hasCoords = wPtr[i].has_coords != 0;
        w.isQueryPath = wPtr[i].is_query_path != 0;
        w.weight = wPtr[i].weight;
        const size_t start = wPtr[i].step_offset;
        const size_t end = start + wPtr[i].step_count;
        if (sPtr && end <= sCount) {
            w.steps.reserve(wPtr[i].step_count);
            for (size_t j = start; j < end; ++j) {
                w.steps.push_back(GbzSubgraphWalkStep{
                    sPtr[j].node_id,
                    sPtr[j].is_rev != 0
                });
            }
        }
        out.walks.push_back(std::move(w));
    }

    bgz_subgraph_free(raw);
    return out;
}

} // namespace

std::string GbzPathInfo::panSnPrefix() const {
    if (sample == "_gbwt_ref" && haplotype == 0)
        return contig;
    if (sample.empty())
        return contig;
    return sample + "#" + std::to_string(haplotype) + "#" + contig;
}

std::string GbzPathInfo::displayName() const {
    std::string res = panSnPrefix();
    if (fragment > 0)
        res += "@" + std::to_string(fragment);
    return res;
}

GbzSession::GbzSession(QString fileName, BandageGbzSession *raw)
    : m_fileName(std::move(fileName)), m_raw(raw) {}

GbzSession::~GbzSession() {
    if (m_raw) {
        bgz_close(m_raw);
        m_raw = nullptr;
    }
}

GbzSession::GbzSession(GbzSession &&other) noexcept
    : m_fileName(std::move(other.m_fileName)), m_raw(std::exchange(other.m_raw, nullptr)) {}

GbzSession &GbzSession::operator=(GbzSession &&other) noexcept {
    if (this != &other) {
        if (m_raw)
            bgz_close(m_raw);
        m_fileName = std::move(other.m_fileName);
        m_raw = std::exchange(other.m_raw, nullptr);
    }
    return *this;
}

bool GbzSession::isGbzMagicFile(const QString &fileName) {
    QFile f(fileName);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QByteArray magic = f.read(4);
    if (magic.size() != 4)
        return false;
    // Little-endian GBZPayload::TAG = 0x205A4247 -> ASCII "GBZ "
    return magic == QByteArray("GBZ ", 4);
}

bool GbzSession::isSqliteGbzBaseFile(const QString &fileName) {
    QFile f(fileName);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QByteArray magic = f.read(16);
    if (magic != QByteArray("SQLite format 3\0", 16))
        return false;
    return fileName.endsWith(".gbz.db", Qt::CaseInsensitive) ||
           fileName.endsWith(".gbz-base", Qt::CaseInsensitive) ||
           fileName.endsWith(".db", Qt::CaseInsensitive);
}

bool GbzSession::isGbzOrDbFile(const QString &fileName) {
    QFileInfo info(fileName);
    if (!info.isFile())
        return false;
    if (fileName.endsWith(".gbz", Qt::CaseInsensitive) ||
        fileName.endsWith(".gbz.db", Qt::CaseInsensitive) ||
        fileName.endsWith(".gbz-base", Qt::CaseInsensitive))
        return true;
    return isGbzMagicFile(fileName) || isSqliteGbzBaseFile(fileName);
}

bandage::Expected<std::shared_ptr<GbzSession>> GbzSession::open(const QString &fileName) {
    char *err = nullptr;
    QByteArray utf8 = fileName.toUtf8();
    BandageGbzSession *raw = bgz_open(utf8.constData(), &err);
    if (!raw)
        return bandage::createStringError(takeError(err, "Failed to open GBZ session"));
    return std::shared_ptr<GbzSession>(new GbzSession(fileName, raw));
}

bool GbzSession::isSqliteDb() const {
    return m_raw && bgz_is_sqlite(m_raw) != 0;
}

uint64_t GbzSession::totalNodes() const {
    return m_raw ? bgz_total_nodes(m_raw) : 0;
}

uint64_t GbzSession::totalPaths() const {
    return m_raw ? bgz_total_paths(m_raw) : 0;
}

bandage::Expected<std::vector<GbzPathInfo>> GbzSession::listPaths() const {
    if (!m_raw)
        return bandage::createStringError("GBZ session is closed");
    char *err = nullptr;
    const BandageGbzPathList *list = bgz_list_paths(m_raw, &err);
    if (!list)
        return bandage::createStringError(takeError(err, "Failed to list GBZ paths"));

    std::vector<GbzPathInfo> result;
    result.reserve(list->count);
    for (size_t i = 0; i < list->count; ++i) {
        const BandageGbzPathInfo &item = list->items[i];
        GbzPathInfo info;
        if (item.sample)
            info.sample = item.sample;
        if (item.contig)
            info.contig = item.contig;
        info.haplotype = item.haplotype;
        info.fragment = item.fragment;
        info.lengthBp = item.length_bp;
        info.isIndexed = item.is_indexed;
        result.push_back(std::move(info));
    }
    bgz_path_list_free(list);
    return result;
}

bandage::Expected<GbzSubgraph> GbzSession::extractRegion(
    const std::string &sample,
    std::optional<uint32_t> haplotype,
    const std::string &contig,
    uint64_t startBp,
    uint64_t endBp,
    uint32_t contextBp,
    GbzSnarlMode snarlMode,
    uint64_t maxNodes) const {
    if (!m_raw)
        return bandage::createStringError("GBZ session is closed");
    char *err = nullptr;
    const int64_t hapArg = haplotype.has_value() ? static_cast<int64_t>(*haplotype) : -1;
    BandageGbzSubgraph *raw = bgz_extract_region(
        m_raw,
        sample.empty() ? nullptr : sample.c_str(),
        hapArg,
        contig.c_str(),
        startBp,
        endBp,
        contextBp,
        static_cast<uint32_t>(snarlMode),
        maxNodes,
        &err);
    if (!raw)
        return bandage::createStringError(takeError(err, "GBZ region extraction failed"));
    return marshalSubgraph(raw);
}

bandage::Expected<GbzSubgraph> GbzSession::extractNodes(
    const std::vector<uint64_t> &nodeIds,
    uint32_t contextBp,
    GbzSnarlMode snarlMode,
    uint64_t maxNodes) const {
    if (!m_raw)
        return bandage::createStringError("GBZ session is closed");
    if (nodeIds.empty())
        return bandage::createStringError("No node IDs specified");
    char *err = nullptr;
    BandageGbzSubgraph *raw = bgz_extract_nodes(
        m_raw,
        nodeIds.data(),
        nodeIds.size(),
        contextBp,
        static_cast<uint32_t>(snarlMode),
        maxNodes,
        &err);
    if (!raw)
        return bandage::createStringError(takeError(err, "GBZ node extraction failed"));
    return marshalSubgraph(raw);
}

bandage::Expected<GbzSubgraph> GbzSession::extractEntire(uint64_t maxNodes) const {
    if (!m_raw)
        return bandage::createStringError("GBZ session is closed");
    char *err = nullptr;
    BandageGbzSubgraph *raw = bgz_extract_entire(m_raw, maxNodes, &err);
    if (!raw)
        return bandage::createStringError(takeError(err, "GBZ full graph extraction failed"));
    return marshalSubgraph(raw);
}

bandage::Error GbzSession::createDbFromGbz(
    const QString &gbzPath,
    const QString &outDbPath,
    const std::string &referenceSamplesSpaceSep) {
    char *err = nullptr;
    QByteArray inUtf8 = gbzPath.toUtf8();
    QByteArray outUtf8 = outDbPath.toUtf8();
    const char *refPtr = referenceSamplesSpaceSep.empty() ? nullptr : referenceSamplesSpaceSep.c_str();
    uint8_t ok = bgz_create_db_from_file(inUtf8.constData(), outUtf8.constData(), refPtr, &err);
    if (ok == 0)
        return bandage::createStringError(takeError(err, "Failed to build GBZ-base SQLite database"));
    return bandage::Error::success();
}

bandage::Error GbzSession::writeSyntheticTestGbz(
    const QString &outGbzPath,
    bool pggbHaplotypeOnly) {
    char *err = nullptr;
    QByteArray outUtf8 = outGbzPath.toUtf8();
    uint8_t ok = bgz_write_synthetic_test_gbz(outUtf8.constData(), pggbHaplotypeOnly ? 1 : 0, &err);
    if (ok == 0)
        return bandage::createStringError(takeError(err, "Failed to write synthetic test GBZ"));
    return bandage::Error::success();
}

} // namespace io
