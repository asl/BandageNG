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

#include "graphscope.h"
#include "genomicregion.h"

#include "graphsearch/queries.h"

#include "program/settings.h"

#include "assemblygraph.h"
#include "debruijnnode.h"
#include "path.h"

#include <algorithm>
#include <limits>
#include <unordered_set>
#include <vector>

namespace graph {
    static QStringList splitCommaSeparated(QString text) {
        text = text.simplified();
        QStringList tokens = text.split(',');
        QStringList out;
        for (QString token : tokens) {
            token = token.trimmed();
            if (!token.isEmpty())
                out.push_back(token);
        }
        return out;
    }

    static void appendUnique(std::vector<OrientedNode> &nodes,
                             std::unordered_set<OrientedNode> &seen,
                             const std::vector<OrientedNode> &more) {
        for (OrientedNode node : more) {
            if (seen.insert(node).second)
                nodes.push_back(node);
        }
    }

    static bandage::Expected<std::vector<OrientedNode>>
    textError(std::string title, std::string message) {
        return bandage::make_error<bandage::TextError>(std::move(title), std::move(message));
    }

    bandage::Expected<std::vector<OrientedNode>>
    getStartingNodes(const AssemblyGraph &graph, const Scope &graphScope) {
        switch (graphScope.graphScope()) {
            default:
                return std::vector<OrientedNode>{};
            case AROUND_NODE: {
                if (AssemblyGraph::checkIfStringHasNodes(graphScope.nodeList())) {
                    return textError("No starting nodes",
                                     "Please enter at least one node when drawing the graph using the 'Around node(s)' scope. "
                                     "Separate multiple nodes with commas.");
                }

                // Make sure the nodes the user typed in are actually in the graph.
                std::vector<QString> nodesNotInGraph;
                std::vector<OrientedNode> nodesInGraph =
                        graph.getNodesFromStringList(graphScope.nodeList(),
                                                     g_settings->startingNodesExactMatch,
                                                     &nodesNotInGraph);
                if (!nodesNotInGraph.empty()) {
                    return textError("Nodes not found",
                                     AssemblyGraph::generateNodesNotFoundErrorMessage(
                                             nodesNotInGraph, g_settings->startingNodesExactMatch));
                }

                return nodesInGraph;
            }
            case AROUND_PATHS: {
                auto pathIt = graph.m_deBruijnGraphPaths.find(graphScope.path().toStdString());
                if (pathIt == graph.m_deBruijnGraphPaths.end())
                    return textError("Invalid path", "No path with such name is loaded");

                return pathIt->nodes();
            }
            case AROUND_WALKS: {
                const Walk *walk = graph.findWalk(graphScope.walk().toStdString());
                if (!walk)
                    return textError("Invalid walk", "No walk with such sequence name is loaded");

                return walk->walk.nodes();
            }
            case AROUND_COMPONENT: {
                QStringList pathNames = splitCommaSeparated(graphScope.componentPaths());
                QStringList walkNames = splitCommaSeparated(graphScope.componentWalks());
                bool hasNodes = !AssemblyGraph::checkIfStringHasNodes(graphScope.componentNodes());

                if (!hasNodes && pathNames.empty() && walkNames.empty()) {
                    return textError("No starting nodes",
                                     "Please enter at least one node, path or walk when drawing the graph using the "
                                     "'Around connected component' scope. Separate multiple names with commas.");
                }

                std::unordered_set<OrientedNode> seen;
                std::vector<OrientedNode> nodesInGraph;

                if (hasNodes) {
                    std::vector<QString> nodesNotInGraph;
                    auto fromNodes = graph.getNodesFromStringList(graphScope.componentNodes(),
                                                                  g_settings->startingNodesExactMatch,
                                                                  &nodesNotInGraph);
                    if (!nodesNotInGraph.empty()) {
                        return textError("Nodes not found",
                                         AssemblyGraph::generateNodesNotFoundErrorMessage(
                                                 nodesNotInGraph, g_settings->startingNodesExactMatch));
                    }
                    appendUnique(nodesInGraph, seen, fromNodes);
                }

                QStringList missingPaths;
                for (const QString &name : pathNames) {
                    auto pathIt = graph.m_deBruijnGraphPaths.find(name.toStdString());
                    if (pathIt == graph.m_deBruijnGraphPaths.end()) {
                        missingPaths.push_back(name);
                        continue;
                    }
                    appendUnique(nodesInGraph, seen, pathIt->nodes());
                }
                if (!missingPaths.empty()) {
                    return textError("Invalid path",
                                     ("No path with such name is loaded: " + missingPaths.join(", ")).toStdString());
                }

                QStringList missingWalks;
                for (const QString &name : walkNames) {
                    const Walk *walk = graph.findWalk(name.toStdString());
                    if (!walk) {
                        missingWalks.push_back(name);
                        continue;
                    }
                    appendUnique(nodesInGraph, seen, walk->walk.nodes());
                }
                if (!missingWalks.empty()) {
                    return textError("Invalid walk",
                                     ("No walk with such sequence name is loaded: " + missingWalks.join(", ")).toStdString());
                }

                if (nodesInGraph.empty()) {
                    return textError("No starting nodes",
                                     "The specified nodes, paths and walks did not match anything in the graph.");
                }

                return nodesInGraph;
            }
            case AROUND_QUERY_HITS: {
                std::vector<OrientedNode> startingNodes;
                if (const auto *queries = graphScope.queries())
                    startingNodes = queries->getNodesFromHits(graphScope.queryName());
                if (startingNodes.empty()) {
                    return textError("No hits",
                                     "To draw the graph around graph hits, you must first conduct a graph search.");
                }
                return startingNodes;
            }
            case DEPTH_RANGE: {
                if (graphScope.minDepth() > graphScope.maxDepth()) {
                    return textError("Invalid depth range",
                                     "The maximum depth must be greater than or equal to the minimum depth.");
                }

                auto startingNodes = graph.getNodesInDepthRange(graphScope.minDepth(), graphScope.maxDepth());
                if (startingNodes.empty()) {
                    return textError("No nodes in range",
                                     "There are no nodes with depths in the specified range.");
                }
                return startingNodes;
            }
            case AROUND_REGION: {
                auto parsed = GenomicRegion::parse(graphScope.region().toStdString());
                if (!parsed)
                    return textError("Invalid genomic region", bandage::toString(parsed.takeError()));
                const GenomicRegion &reg = *parsed;

                // If a GBZ dynamic window slice just populated this AssemblyGraph, draw the whole sliced window.
                if (graph.isGbzWindowActive()) {
                    std::vector<OrientedNode> allPositive;
                    allPositive.reserve(graph.m_deBruijnGraphNodes.size() / 2 + 1);
                    for (OrientedNode node : graph.canonical_nodes())
                        allPositive.push_back(node);
                    return allPositive;
                }

                std::unordered_set<OrientedNode> seen;
                std::vector<OrientedNode> startingNodes;

                // TODO: Replace with std::string_view::ends_with in C++20.
                auto ends_with = [](std::string_view str, std::string_view suffix) {
                    return str.size() >= suffix.size() &&
                           str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
                };

                // 1. Check GFA Walks (with 0-based seqStart..seqEnd interval semantics)
                for (const Walk &w : graph.m_deBruijnGraphWalks) {
                    if (w.seqId != reg.contig)
                        continue;
                    if (!reg.sample.empty() && w.sampleId != reg.sample)
                        continue;
                    if (reg.haplotype.has_value() && w.hapIndex != *reg.haplotype)
                        continue;

                    uint64_t walkEnd = w.seqEnd;
                    if (walkEnd <= w.seqStart)
                        walkEnd = w.seqStart + static_cast<uint64_t>(std::max<int>(0, w.walk.getLength()));
                    if (walkEnd <= reg.start || w.seqStart >= reg.end)
                        continue;

                    uint64_t overlapStart = std::max(reg.start, w.seqStart) - w.seqStart;
                    uint64_t overlapEnd = std::min(reg.end, walkEnd) - w.seqStart;
                    if (overlapEnd <= overlapStart)
                        continue;

                    int maxInt = std::numeric_limits<int>::max();
                    int pos1Start = static_cast<int>(std::min<uint64_t>(overlapStart + 1, static_cast<uint64_t>(maxInt)));
                    int pos1End = static_cast<int>(std::min<uint64_t>(overlapEnd, static_cast<uint64_t>(maxInt)));
                    if (pos1End >= pos1Start)
                        appendUnique(startingNodes, seen, w.walk.getNodesAt(pos1Start, pos1End));
                }

                // 2. Check GFA Paths (exact PanSN match or '#<contig>' / bare contig match)
                if (startingNodes.empty()) {
                    std::string target = reg.targetName();
                    std::string suffix = "#" + reg.contig;
                    std::string key;
                    for (auto it = graph.m_deBruijnGraphPaths.begin(); it != graph.m_deBruijnGraphPaths.end(); ++it) {
                        it.key(key);
                        bool match = (key == target) || (key == reg.contig) ||
                                     (reg.sample.empty() && ends_with(key, suffix));
                        if (!match)
                            continue;
                        int pLen = it->getLength();
                        if (pLen <= 0 || static_cast<uint64_t>(pLen) <= reg.start)
                            continue;
                        int pos1Start = static_cast<int>(reg.start) + 1;
                        int pos1End = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(pLen), reg.end));
                        if (pos1End >= pos1Start)
                            appendUnique(startingNodes, seen, it->getNodesAt(pos1Start, pos1End));
                    }
                }

                // 3. Check rGFA tags (SN:Z + SO:i/SS:i)
                if (startingNodes.empty()) {
                    for (const auto &[nodePtr, tags] : graph.m_nodeTags) {
                        if (!nodePtr)
                            continue;
                        auto sn = gfa::getTag<std::string>("SN", tags);
                        if (!sn || *sn != reg.contig)
                            continue;
                        auto so = gfa::getTag<int64_t>("SO", tags);
                        if (!so)
                            so = gfa::getTag<int64_t>("SS", tags);
                        if (!so || *so < 0)
                            continue;
                        uint64_t nodeStart = static_cast<uint64_t>(*so);
                        uint64_t nodeLen = static_cast<uint64_t>(std::max<int>(0, nodePtr->getLength()));
                        uint64_t nodeEnd = nodeStart + nodeLen;
                        if (nodeEnd > reg.start && nodeStart < reg.end) {
                            OrientedNode on(const_cast<DeBruijnNode *>(nodePtr));
                            if (seen.insert(on).second)
                                startingNodes.push_back(on);
                        }
                    }
                }

                if (startingNodes.empty()) {
                    return textError("Region not found",
                                     QString("No nodes or walks matched genomic region '%1'.").arg(graphScope.region()).toStdString());
                }
                return startingNodes;
            }
        }

        return std::vector<OrientedNode>{};
    }

    Scope scope(GraphScope graphScope, const QString &nodesList,
                double minDepthRange, double maxDepthRange,
                const search::Queries *queries, const QString &queryName,
                const QString &pathName, unsigned distance,
                const QString &walkName, const QString &region) {
        switch (graphScope) {
            case WHOLE_GRAPH:
                return Scope::wholeGraph();
            case AROUND_NODE:
                return Scope::aroundNodes(nodesList, distance);
            case AROUND_PATHS:
                return Scope::aroundPath(pathName, distance);
            case AROUND_WALKS:
                return Scope::aroundWalk(walkName.isEmpty() ? pathName : walkName, distance);
            case AROUND_QUERY_HITS:
                return Scope::aroundHits(queries, queryName, distance);
            case DEPTH_RANGE:
                return Scope::depthRange(minDepthRange, maxDepthRange);
            case AROUND_COMPONENT:
                return Scope::aroundComponent(nodesList, pathName, walkName);
            case AROUND_REGION:
                return Scope::aroundRegion(region, distance);
        }

        assert(0 && "Invalid scope!");
        return Scope::wholeGraph();
    }

    Scope Scope::aroundHits(const search::Queries &queries, const QString& queryName,
                            unsigned distance) {
        return aroundHits(&queries, queryName, distance);
    }

    Scope Scope::aroundHits(const search::Queries *queries, const QString& queryName,
                            unsigned distance) {
        Scope res;
        res.m_scope = AROUND_QUERY_HITS;
        res.m_opt = std::make_pair(queries, queryName);
        res.m_distance = distance;

        return res;
    }

    Scope Scope::aroundComponent(QString nodes, QString paths, QString walks) {
        Scope res;
        res.m_scope = AROUND_COMPONENT;
        res.m_opt = ComponentSeed{std::move(nodes), std::move(paths), std::move(walks)};
        return res;
    }
}
