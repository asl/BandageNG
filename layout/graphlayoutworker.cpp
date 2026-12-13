// Copyright 2017 Ryan Wick
// Copyright 2022 Anton Korobeynikov

// This file is part of Bandage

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

#include "graphlayoutworker.h"
#include "graphlayout.h"
#include "graph/assemblygraph.h"
#include "graph/debruijnnode.h"
#include "graph/debruijnedge.h"

#include "program/settings.h"

#include "ogdf/basic/Graph.h"
#include "ogdf/basic/GraphAttributes.h"
#include "ogdf/basic/Math.h"
#include "ogdf/basic/basic.h"
#include "ogdf/basic/simple_graph_alg.h"
#include "ogdf/energybased/FMMMLayout.h"
#include "ogdf/energybased/FastMultipoleEmbedder.h"
#include "ogdf/energybased/fast_multipole_embedder/GalaxyMultilevel.h"
#include "ogdf/energybased/fmmm/FMMMOptions.h"
#include "ogdf/energybased/fmmm/MAARPacking.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

#include <QFutureSynchronizer>
#include <QString>
#include <QtConcurrent>

#include <climits>
#include <ctime>
#include <functional>
#include <mutex>
#include <unordered_set>

// Thread-safe progress accumulator. Progress is a (value, max) pair with
// max = totalWork + 2: layout work advances value from 0 to totalWork, then the
// packing step is reported at totalWork and the finalizing step at totalWork + 1.
// Emission happens under the mutex, so a queued connection sees values in order
// and the value never decreases.
class ProgressTracker {
public:
    using Sink = std::function<void(int, int, const QString &)>;

    ProgressTracker(uint64_t totalWork, Sink sink)
            : m_total(std::min<uint64_t>(std::max<uint64_t>(totalWork, 1), INT_MAX - 2)),
              m_max(static_cast<int>(m_total) + 2),
              m_sink(std::move(sink)),
              // Do not flood the consumer with more than ~500 updates between stages.
              m_minStep(std::max<int>(1, m_max / 500)) {}

    int max() const { return m_max; }
    uint64_t total() const { return m_total; }

    // Adds completed layout work (in node-count units).
    void advance(uint64_t delta) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_done = std::min<uint64_t>(m_total, m_done + delta);
        const int value = static_cast<int>(m_done);
        if (value - m_lastValue >= m_minStep)
            emitLocked(value);
    }

    // Switches to a new stage; always emitted, value never goes backwards.
    void stage(const QString &message, uint64_t value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_message = message;
        emitLocked(static_cast<int>(std::min<uint64_t>(value, static_cast<uint64_t>(m_max))));
    }

private:
    void emitLocked(int value) {
        value = std::max(value, m_lastValue);
        m_lastValue = value;
        if (m_sink)
            m_sink(value, m_max, m_message);
    }

    const uint64_t m_total;
    const int m_max;
    Sink m_sink;
    const int m_minStep;
    std::mutex m_mutex;
    uint64_t m_done = 0;
    int m_lastValue = -1;
    QString m_message;
};

// Progress of a single connected component, expressed as a fraction of the
// component's weight (its node count) and forwarded to the shared tracker.
class ComponentProgress {
public:
    ComponentProgress(ProgressTracker *tracker, uint64_t weight)
            : m_tracker(tracker), m_weight(weight) {}

    void advanceTo(double fraction) {
        if (!m_tracker)
            return;
        fraction = std::min(1.0, std::max(0.0, fraction));
        const uint64_t target = static_cast<uint64_t>(std::llround(static_cast<double>(m_weight) * fraction));
        if (target > m_done) {
            m_tracker->advance(target - m_done);
            m_done = target;
        }
    }

    void finish() { advanceTo(1.0); }

private:
    ProgressTracker *m_tracker;
    uint64_t m_weight;
    uint64_t m_done = 0;
};

class GraphLayouter {
public:
    GraphLayouter(int graphLayoutQuality,
                  bool useLinearLayout,
                  double graphLayoutComponentSeparation,
                  double aspectRatio = 1.333333,
                  int layoutSeed = -1);
    virtual ~GraphLayouter() = default;
    virtual void init() = 0;
    virtual void cancel() = 0;
    virtual void run(ogdf::GraphAttributes &GA, const ogdf::EdgeArray<double> &edges,
                     ComponentProgress *progress = nullptr) = 0;

protected:
    int m_graphLayoutQuality;
    bool m_useLinearLayout;
    double m_graphLayoutComponentSeparation;
    double m_aspectRatio;
    int m_layoutSeed;
};

GraphLayouter::GraphLayouter(int graphLayoutQuality, bool useLinearLayout,
                             double graphLayoutComponentSeparation, double aspectRatio,
                             int layoutSeed)
        :   m_graphLayoutQuality(graphLayoutQuality),
            m_useLinearLayout(useLinearLayout),
            m_graphLayoutComponentSeparation(graphLayoutComponentSeparation),
            m_aspectRatio(aspectRatio),
            m_layoutSeed(layoutSeed)
{}

class FMMGraphLayout : public GraphLayouter {
public:
    using GraphLayouter::GraphLayouter;

    void init() override {
        init(m_layout);
    }

    void cancel() override {
        m_layout.fixedIterations(0);
        m_layout.fineTuningIterations(0);
        m_layout.threshold(std::numeric_limits<double>::max());
    }

    // FMMMLayout has no progress hooks; the caller reports completion.
    void run(ogdf::GraphAttributes &GA, const ogdf::EdgeArray<double> &edges,
             ComponentProgress *) override {
        m_layout.call(GA, edges);
    }

private:
    void init(ogdf::FMMMLayout &layout) const {
        if (m_layoutSeed < 0)
            layout.randSeed(static_cast<int>(clock()));
        else
            layout.randSeed(m_layoutSeed);
        layout.useHighLevelOptions(false);
        layout.unitEdgeLength(1.0);
        layout.allowedPositions(ogdf::FMMMOptions::AllowedPositions::All);
        layout.pageRatio(m_aspectRatio);
        layout.minDistCC(m_graphLayoutComponentSeparation);
        layout.stepsForRotatingComponents(0); // Rotation is performed once in reassembleDrawings().
        if (m_useLinearLayout)
            layout.initialPlacementForces(ogdf::FMMMOptions::InitialPlacementForces::KeepPositions);
        else if (m_layoutSeed < 0)
            layout.initialPlacementForces(ogdf::FMMMOptions::InitialPlacementForces::RandomTime);
        else
            layout.initialPlacementForces(ogdf::FMMMOptions::InitialPlacementForces::RandomRandIterNr);

        switch (m_graphLayoutQuality) {
            case 0:
                layout.fixedIterations(3);
                layout.fineTuningIterations(1);
                layout.nmPrecision(2);
                break;
            case 1:
                layout.fixedIterations(15);
                layout.fineTuningIterations(10);
                layout.nmPrecision(2);
                break;
            case 2:
                layout.fixedIterations(30);
                layout.fineTuningIterations(20);
                layout.nmPrecision(4);
                break;
            case 3:
                layout.fixedIterations(60);
                layout.fineTuningIterations(40);
                layout.nmPrecision(6);
                break;
            case 4:
                layout.fixedIterations(120);
                layout.fineTuningIterations(60);
                layout.nmPrecision(8);
                break;
        }
    }

    ogdf::FMMMLayout m_layout;
};

class FMMEGraphLayout : public GraphLayouter {
    using GalaxyMultilevel = ogdf::fast_multipole_embedder::GalaxyMultilevel;
    using GalaxyMultilevelBuilder = ogdf::fast_multipole_embedder::GalaxyMultilevelBuilder;

    struct MultilevelChain {
        GalaxyMultilevel *finest = nullptr;
        GalaxyMultilevel *coarsest = nullptr;

        ~MultilevelChain() {
            GalaxyMultilevel *level = coarsest;
            while (level) {
                GalaxyMultilevel *next = level->m_pFinerMultiLevel;
                delete level->m_pNodeInfo;
                delete level->m_pEdgeInfo;
                if (level != finest)
                    delete level->m_pGraph;
                delete level;
                level = next;
            }
        }
    };

public:
    FMMEGraphLayout(int graphLayoutQuality,
                    bool useLinearLayout,
                    double graphLayoutComponentSeparation,
                    double aspectRatio,
                    int layoutSeed,
                    const std::atomic<bool> *cancelFlag,
                    uint32_t maxThreads = 0)
            : GraphLayouter(graphLayoutQuality, useLinearLayout,
                            graphLayoutComponentSeparation, aspectRatio, layoutSeed),
              m_cancelFlag(cancelFlag),
              m_maxThreads(maxThreads) {}

    void init() override {
        switch (m_graphLayoutQuality) {
            case 0:
                m_baseIterations = 8;
                m_multipolePrecision = 2;
                break;
            case 1:
                m_baseIterations = 20;
                m_multipolePrecision = 3;
                break;
            case 2:
                m_baseIterations = 40;
                m_multipolePrecision = 4;
                break;
            case 3:
                m_baseIterations = 80;
                m_multipolePrecision = 5;
                break;
            case 4:
            default:
                m_baseIterations = 140;
                m_multipolePrecision = 6;
                break;
        }
    }

    void cancel() override {
        // Cancellation is driven via the shared atomic m_cancelFlag checked in
        // coarsening, refinement, and inside FastMultipoleEmbedder kernels.
    }

    void run(ogdf::GraphAttributes &GA, const ogdf::EdgeArray<double> &edges,
             ComponentProgress *progress) override {
        if (isCancelled())
            return;

        const ogdf::Graph &G = GA.constGraph();
        if (G.numberOfNodes() == 0)
            return;
        if (G.numberOfNodes() == 1) {
            ogdf::node v = G.firstNode();
            GA.x(v) = 0.0;
            GA.y(v) = 0.0;
            return;
        }

        const int seed = (m_layoutSeed < 0) ? static_cast<int>(clock()) : m_layoutSeed;
        ogdf::setSeed(seed);

        ogdf::NodeArray<float> nodeRadius(G);
        for (ogdf::node v : G.nodes) {
            const double w = GA.width(v);
            const double h = GA.height(v);
            nodeRadius[v] = static_cast<float>(std::hypot(w, h) * 0.5);
        }

        // Match FMMMLayout's BoundingCircle ideal edge length formula so FMME and
        // FMMM components share the same visual scale.
        ogdf::EdgeArray<double> idealEdgeLength(G);
        for (ogdf::edge e : G.edges) {
            const double baseLen = (edges[e] > 0.0) ? edges[e] : 1.0;
            idealEdgeLength[e] = baseLen + nodeRadius[e->source()] + nodeRadius[e->target()];
        }

        constexpr int kCoarsestNodeBound = 25;
        if (G.numberOfNodes() <= kCoarsestNodeBound || G.numberOfEdges() == 0) {
            ogdf::EdgeArray<float> fmeEdgeLen(G);
            for (ogdf::edge e : G.edges)
                fmeEdgeLen[e] = static_cast<float>(idealEdgeLength[e] * 0.25);

            ogdf::FastMultipoleEmbedder fme;
            fme.setNumberOfThreads(m_maxThreads);
            fme.setMultipolePrec(m_multipolePrecision);
            fme.setRandomize(true);
            fme.setNumIterations(iterationsForLevel(0));
            fme.setStopCritForce(0.01);
            fme.setCancelFlag(m_cancelFlag);
            fme.call(GA, fmeEdgeLen, nodeRadius);

            rescaleToIdealEdgeLength(G, GA, idealEdgeLength);
            return;
        }

        // Declared before the per-level NodeArray/EdgeArray buffers so those
        // buffers unregister from level graphs before MultilevelChain deletes them.
        MultilevelChain chain;
        chain.finest = new GalaxyMultilevel(const_cast<ogdf::Graph *>(&G));
        chain.coarsest = chain.finest;

        for (ogdf::node v : G.nodes) {
            auto &nodeInfo = (*chain.finest->m_pNodeInfo)[v];
            nodeInfo.mass = 1.0f;
            nodeInfo.radius = nodeRadius[v];
        }
        for (ogdf::edge e : G.edges) {
            (*chain.finest->m_pEdgeInfo)[e].length = static_cast<float>(idealEdgeLength[e]);
        }

        int numLevels = 1;
        int currentLevelNr = 0;
        GalaxyMultilevel *currentLevel = chain.finest;

        GalaxyMultilevelBuilder builder;
        while (!isCancelled() &&
               currentLevel->m_pGraph->numberOfNodes() > kCoarsestNodeBound) {
            const int prevNodes = currentLevel->m_pGraph->numberOfNodes();
            GalaxyMultilevel *nextCoarse = builder.build(currentLevel);
            if (nextCoarse->m_pGraph->numberOfNodes() >= prevNodes) {
                delete nextCoarse->m_pNodeInfo;
                delete nextCoarse->m_pEdgeInfo;
                delete nextCoarse->m_pGraph;
                delete nextCoarse;
                currentLevel->m_pCoarserMultiLevel = nullptr;
                break;
            }
            currentLevel = nextCoarse;
            chain.coarsest = currentLevel;
            ++numLevels;
            ++currentLevelNr;
        }

        if (isCancelled())
            return;

        ogdf::NodeArray<float> nodeXPos1;
        ogdf::NodeArray<float> nodeYPos1;
        ogdf::NodeArray<float> nodeXPos2;
        ogdf::NodeArray<float> nodeYPos2;
        ogdf::EdgeArray<float> curEdgeLength;
        ogdf::NodeArray<float> curNodeSize;

        ogdf::NodeArray<float> *curX = &nodeXPos1;
        ogdf::NodeArray<float> *curY = &nodeYPos1;
        ogdf::NodeArray<float> *lastX = &nodeXPos2;
        ogdf::NodeArray<float> *lastY = &nodeYPos2;

        auto initLevel = [&](GalaxyMultilevel *level) {
            const ogdf::Graph &levelG = *level->m_pGraph;
            curX->init(levelG, 0.0f);
            curY->init(levelG, 0.0f);
            curEdgeLength.init(levelG, 1.0f);
            curNodeSize.init(levelG, 1.0f);
            for (ogdf::node v : levelG.nodes)
                curNodeSize[v] = (*level->m_pNodeInfo)[v].radius;
            for (ogdf::edge e : levelG.edges)
                curEdgeLength[e] = (*level->m_pEdgeInfo)[e].length * 0.25f;
        };

        auto layoutLevel = [&](GalaxyMultilevel *level, int levelNr) {
            ogdf::FastMultipoleEmbedder fme;
            fme.setNumberOfThreads(m_maxThreads);
            fme.setMultipolePrec(m_multipolePrecision);
            fme.setRandomize(levelNr == (numLevels - 1));
            fme.setNumIterations(iterationsForLevel(static_cast<uint32_t>(levelNr)));
            fme.setStopCritForce(0.01);
            fme.setCancelFlag(m_cancelFlag);
            fme.call(*level->m_pGraph, *curX, *curY, curEdgeLength, curNodeSize);
        };

        // Estimated cost of each level: nodes * iterations. Levels are laid out
        // coarsest first, so progress is the cumulative cost share of finished levels.
        std::vector<double> levelCost(static_cast<size_t>(numLevels), 0.0);
        double totalLevelCost = 0.0;
        {
            int nr = 0;
            for (GalaxyMultilevel *level = chain.finest; level && nr < numLevels;
                 level = level->m_pCoarserMultiLevel, ++nr) {
                levelCost[static_cast<size_t>(nr)] =
                        static_cast<double>(level->m_pGraph->numberOfNodes()) *
                        iterationsForLevel(static_cast<uint32_t>(nr));
                totalLevelCost += levelCost[static_cast<size_t>(nr)];
            }
        }
        double finishedLevelCost = 0.0;
        auto reportLevelDone = [&](int levelNr) {
            finishedLevelCost += levelCost[static_cast<size_t>(levelNr)];
            if (progress && totalLevelCost > 0.0)
                progress->advanceTo(finishedLevelCost / totalLevelCost);
        };

        initLevel(currentLevel);
        layoutLevel(currentLevel, currentLevelNr);
        reportLevelDone(currentLevelNr);

        constexpr float kLevelScaleFactor = 1.4f;
        while (currentLevelNr > 0) {
            currentLevel = currentLevel->m_pFinerMultiLevel;
            std::swap(lastX, curX);
            std::swap(lastY, curY);
            --currentLevelNr;

            initLevel(currentLevel);

            const ogdf::Graph &levelG = *currentLevel->m_pGraph;
            for (ogdf::node v : levelG.nodes) {
                const auto &nodeInfo = (*currentLevel->m_pNodeInfo)[v];
                const float x = (*lastX)[nodeInfo.parent] + static_cast<float>(ogdf::randomDouble(-1.0, 1.0));
                const float y = (*lastY)[nodeInfo.parent] + static_cast<float>(ogdf::randomDouble(-1.0, 1.0));
                (*curX)[v] = x * kLevelScaleFactor;
                (*curY)[v] = y * kLevelScaleFactor;
            }

            // If cancelled, skip remaining force iterations while still propagating
            // the last laid-out coarse positions down to the finest level.
            if (!isCancelled()) {
                layoutLevel(currentLevel, currentLevelNr);
                reportLevelDone(currentLevelNr);
            }
        }

        for (ogdf::node v : G.nodes) {
            const double x = (*curX)[v];
            const double y = (*curY)[v];
            GA.x(v) = std::isfinite(x) ? x : 0.0;
            GA.y(v) = std::isfinite(y) ? y : 0.0;
        }
        rescaleToIdealEdgeLength(G, GA, idealEdgeLength);
    }

private:
    bool isCancelled() const {
        return m_cancelFlag && m_cancelFlag->load(std::memory_order_relaxed);
    }

    uint32_t iterationsForLevel(uint32_t levelNr) const {
        constexpr uint32_t kMaxLevelIterations = 500;
        return std::min(m_baseIterations * (levelNr + 1), kMaxLevelIterations);
    }

    static void rescaleToIdealEdgeLength(const ogdf::Graph &G,
                                         ogdf::GraphAttributes &GA,
                                         const ogdf::EdgeArray<double> &idealEdgeLength) {
        double sumReal = 0.0;
        double sumIdeal = 0.0;
        for (ogdf::edge e : G.edges) {
            const ogdf::node u = e->source();
            const ogdf::node v = e->target();
            sumIdeal += idealEdgeLength[e];
            sumReal += std::hypot(GA.x(u) - GA.x(v), GA.y(u) - GA.y(v));
        }
        if (sumReal <= 0.0 || !std::isfinite(sumReal) || !std::isfinite(sumIdeal))
            return;

        const double scale = sumIdeal / sumReal;
        for (ogdf::node v : G.nodes) {
            GA.x(v) *= scale;
            GA.y(v) *= scale;
        }
    }

    const std::atomic<bool> *m_cancelFlag = nullptr;
    uint32_t m_maxThreads = 0;
    uint32_t m_baseIterations = 60;
    uint32_t m_multipolePrecision = 4;
};

GraphLayoutWorker::GraphLayoutWorker(int graphLayoutQuality, bool useLinearLayout,
                                     double graphLayoutComponentSeparation, double aspectRatio,
                                     int layoutSeed,
                                     bool useFastLargeComponentLayout,
                                     int fastLayoutComponentThreshold)
        : m_graphLayoutQuality(graphLayoutQuality),
          m_useLinearLayout(useLinearLayout),
          m_graphLayoutComponentSeparation(graphLayoutComponentSeparation),
          m_aspectRatio(aspectRatio),
          m_layoutSeed(layoutSeed),
          m_useFastLargeComponentLayout(useFastLargeComponentLayout),
          m_fastLayoutComponentThreshold(fastLayoutComponentThreshold) {}

GraphLayoutWorker::~GraphLayoutWorker() = default;

// FIXME: move to settings
static double getNodeLengthPerMegabase() {
    if (g_settings->nodeLengthMode == AUTO_NODE_LENGTH)
        return g_settings->autoNodeLengthPerMegabase;


    return g_settings->manualNodeLengthPerMegabase;
}

static double getDrawnNodeLength(OrientedNode node) {
    double drawnNodeLength = getNodeLengthPerMegabase() * double(node.getLength()) / 1000000.0;
    if (drawnNodeLength < g_settings->minimumNodeLength)
        drawnNodeLength = g_settings->minimumNodeLength;
    return drawnNodeLength;
}

static int getNumberOfOgdfGraphEdges(double drawnNodeLength) {
    int numberOfGraphEdges = ceil(drawnNodeLength / g_settings->nodeSegmentLength);
    if (numberOfGraphEdges <= 0)
        numberOfGraphEdges = 1;
    return numberOfGraphEdges;
}

using OGDFGraphLayout = GraphLayoutStorage<ogdf::node>;

static void addToOgdfGraph(OrientedNode node,
                           ogdf::Graph &ogdfGraph, ogdf::GraphAttributes &GA,
                           ogdf::EdgeArray<double> &edgeLengths,
                           OGDFGraphLayout &layout,
                           double xPos, double yPos, bool linearLayout) {
    // If this orientation or its reverse is already in OGDF, then
    // it's not necessary to make the node. A palindrome is its own reverse.
    if (layout.contains(node) || layout.contains(node.reverse()))
        return;

    // Each node in the graph sense is made up of multiple nodes in the
    // OGDF sense.  This way, graph nodes appear as lines whose length
    // corresponds to the sequence length.
    double drawnNodeLength = getDrawnNodeLength(node);
    int numberOfGraphEdges = getNumberOfOgdfGraphEdges(drawnNodeLength);
    int numberOfGraphNodes = numberOfGraphEdges + 1;
    double drawnLengthPerEdge = drawnNodeLength / numberOfGraphEdges;

    ogdf::node newNode;
    ogdf::node previousNode = nullptr;
    for (int i = 0; i < numberOfGraphNodes; ++i) {
        newNode = ogdfGraph.newNode();
        layout.add(node, newNode);

        if (linearLayout) {
            GA.x(newNode) = xPos;
            GA.y(newNode) = yPos;
            xPos += g_settings->nodeSegmentLength;
        }

        GA.width(newNode) = g_settings->edgeLength;
        GA.height(newNode) = g_settings->edgeLength;

        if (i > 0) {
            ogdf::edge newEdge = ogdfGraph.newEdge(previousNode, newNode);
            edgeLengths[newEdge] = drawnLengthPerEdge;
        }

        previousNode = newNode;
    }
}

static void addToOgdfGraph(const DeBruijnEdge *edge,
                           ogdf::Graph &ogdfGraph, ogdf::EdgeArray<double> &edgeArray,
                           const OGDFGraphLayout &layout,
                           bool reversed) {
    ogdf::node firstEdgeOgdfNode;
    ogdf::node secondEdgeOgdfNode;

    auto [startingNode, endingNode] = edge->orientedEnds(reversed);
    if (layout.contains(startingNode))
        firstEdgeOgdfNode = layout.points(startingNode).back();
    else if (layout.contains(startingNode.reverse()))
        firstEdgeOgdfNode = layout.points(startingNode.reverse()).front();
    else
        return; //Ending node or its reverse complement isn't in OGDF

    if (layout.contains(endingNode))
        secondEdgeOgdfNode = layout.points(endingNode).front();
    else if (layout.contains(endingNode.reverse()))
        secondEdgeOgdfNode = layout.points(endingNode.reverse()).back();
    else
        return; //Ending node or its reverse complement isn't in OGDF

    // If this edge connects a node drawn as a single line to itself, then we
    // don't want to put it in the OGDF graph, because it would be redundant
    // with that line (and created conflict with the node/edge length).
    if (startingNode == endingNode &&
        getNumberOfOgdfGraphEdges(getDrawnNodeLength(startingNode)) == 1)
        return;

    ogdf::edge newEdge = ogdfGraph.newEdge(firstEdgeOgdfNode, secondEdgeOgdfNode);
    edgeArray[newEdge] = g_settings->edgeLength;
}

void determineLinearNodePositions(ogdf::Graph &ogdfGraph,
                                  ogdf::GraphAttributes &ogdfGraphAttributes,
                                  ogdf::EdgeArray<double> &ogdfEdgeLengths,
                                  OGDFGraphLayout &layout) {
    const AssemblyGraph &graph = layout.graph();
    QList<OrientedNode> sortedDrawnNodes;

    // We first try to sort the nodes numerically.
    QList<QPair<int, OrientedNode>> numericallySortedDrawnNodes;
    bool successfulIntConversion = true;
    for (OrientedNode node : graph.oriented_nodes()) {
        if (!successfulIntConversion)
            break;
        if (!node.isDrawn())
            continue;

        const std::string_view nodeName = node.getNameWithoutSign();
        int nodeInt = 0;
        const char *nameEnd = nodeName.data() + nodeName.size();
        auto [parsedEnd, parseError] = std::from_chars(nodeName.data(), nameEnd, nodeInt);
        if (parseError != std::errc() || parsedEnd != nameEnd) {
            successfulIntConversion = false;
            break;
        }
        numericallySortedDrawnNodes.emplace_back(nodeInt, node);
    }

    if (successfulIntConversion) {
        std::sort(numericallySortedDrawnNodes.begin(), numericallySortedDrawnNodes.end(),
                  [](const auto &a, const auto &b) {return a.first < b.first;});
        sortedDrawnNodes.reserve(numericallySortedDrawnNodes.size());
        for (const auto &entry : numericallySortedDrawnNodes)
            sortedDrawnNodes.push_back(entry.second);
    } // If any of the conversions from node name to integer failed, then we instead sort the nodes alphabetically.
    else {
        for (OrientedNode node : graph.oriented_nodes()) {
            if (!node.isDrawn())
                continue;
            sortedDrawnNodes.push_back(node);
        }
        std::sort(sortedDrawnNodes.begin(), sortedDrawnNodes.end(),
                  [](OrientedNode a, OrientedNode b) {
            const std::string_view aName = a.getNameWithoutSign();
            const std::string_view bName = b.getNameWithoutSign();
            const size_t n = std::min(aName.size(), bName.size());
            for (size_t i = 0; i < n; ++i) {
                const unsigned char aChar = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(aName[i])));
                const unsigned char bChar = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(bName[i])));
                if (aChar != bChar)
                    return aChar < bChar;
            }
            return aName.size() < bName.size();
        });
    }

    // Now we add the drawn nodes to the OGDF graph, given them initial positions based on their sort order.
    QSet<QPair<long long, long long> > usedStartPositions;
    double lastXPos = 0.0;
    for (OrientedNode node : sortedDrawnNodes) {
        if (layout.contains(node) || layout.contains(node.reverse()))
            continue;
        std::vector<OrientedNode> upstreamNodes = node.getUpstreamNodes();
        for (size_t j = 0; j < upstreamNodes.size(); ++j) {
            OrientedNode upstreamNode = upstreamNodes[j];
            if (!layout.contains(upstreamNode))
                continue;

            ogdf::node upstreamEnd = layout.points(upstreamNode).back();
            double upstreamEndPos = ogdfGraphAttributes.x(upstreamEnd);
            if (j == 0)
                lastXPos = upstreamEndPos;
            else
                lastXPos = std::max(lastXPos, upstreamEndPos);
        }
        double xPos = lastXPos + g_settings->edgeLength;
        double yPos = 0.0;
        long long intXPos = (long long)(xPos * 100.0);
        long long intYPos = (long long)(yPos * 100.0);
        while (usedStartPositions.contains({intXPos, intYPos})) {
            yPos += g_settings->edgeLength;
            intYPos = (long long)(yPos * 100.0);
        }
        addToOgdfGraph(node, ogdfGraph, ogdfGraphAttributes, ogdfEdgeLengths, layout, xPos, yPos, true);
        usedStartPositions.insert(QPair<long long, long long>(intXPos, intYPos));
        lastXPos = ogdfGraphAttributes.x(layout.points(node).back());
    }
}

static void buildGraph(ogdf::Graph &ogdfGraph,
                       ogdf::GraphAttributes &ogdfGraphAttributes,
                       ogdf::EdgeArray<double> &ogdfEdgeLengths,
                       OGDFGraphLayout &layout,
                       bool useLinearLayout) {
    const AssemblyGraph &graph = layout.graph();
    // If performing a linear layout, we first sort the drawn nodes and add them left-to-right.
    if (useLinearLayout) {
        determineLinearNodePositions(ogdfGraph, ogdfGraphAttributes, ogdfEdgeLengths,
                                     layout);
        // If the layout isn't linear, then we don't worry about the initial positions because they'll be randomised anyway.
    } else {
        for (OrientedNode node : graph.oriented_nodes()) {
            if (!node.isDrawn() ||
                layout.contains(node) || layout.contains(node.reverse()))
                continue;

            addToOgdfGraph(node,
                           ogdfGraph, ogdfGraphAttributes, ogdfEdgeLengths, layout,
                           0.0, 0.0, false);
        }
    }

    // Then loop through each edge in deterministic order, adding it to OGDF if it is drawn.
    // OGDF's FMMM layout depends on edge insertion order.
    for (const DeBruijnEdge *edge : graph.sortedEdges()) {
        if (edge->getOverlapType() == JUMP || edge->getOverlapType() == EXTRA_LINK)
            continue;

        if (edge->isDrawn())
            addToOgdfGraph(edge, ogdfGraph, ogdfEdgeLengths, layout, false);
        if (edge->isDrawnReverse())
            addToOgdfGraph(edge, ogdfGraph, ogdfEdgeLengths, layout, true);
    }
}

using namespace ogdf::energybased;

using OGDFNodeVector = std::vector<ogdf::node>;
using OGDFEdgeVector = std::vector<ogdf::edge>;
using ComponentNodes = std::vector<OGDFNodeVector>;
using ComponentEdges = std::vector<OGDFEdgeVector>;
using RectangleList = ogdf::List<fmmm::Rectangle>;

static fmmm::Rectangle
calculateBoundingRectangle(const ogdf::GraphAttributes &GA,
                           const OGDFNodeVector &nodesInCC,
                           double graphLayoutComponentSeparation,
                           size_t componentIndex) {
    ogdf::node first = nodesInCC.front();
    fmmm::Rectangle r;

    // max_boundary is the maximum of half of the width and half of the
    // height of each node; (needed to be able to tip rectangles over
    // without having access to the height and width of each node)
    double max_boundary = std::max(GA.width(first) / 2, GA.height(first) / 2);
    double x_min = GA.x(first) - max_boundary,
            x_max = GA.x(first) + max_boundary,
            y_min = GA.y(first) - max_boundary,
            y_max = GA.y(first) + max_boundary;

    for (ogdf::node v: nodesInCC) {
        max_boundary = std::max(GA.width(v) / 2, GA.height(v) / 2);
        double act_x_min = GA.x(v) - max_boundary,
                act_x_max = GA.x(v) + max_boundary,
                act_y_min = GA.y(v) - max_boundary,
                act_y_max = GA.y(v) + max_boundary;
        if (act_x_min < x_min) x_min = act_x_min;
        if (act_x_max > x_max) x_max = act_x_max;
        if (act_y_min < y_min) y_min = act_y_min;
        if (act_y_max > y_max) y_max = act_y_max;
    }

    // add offset
    x_min -= graphLayoutComponentSeparation / 2;
    x_max += graphLayoutComponentSeparation / 2;
    y_min -= graphLayoutComponentSeparation / 2;
    y_max += graphLayoutComponentSeparation / 2;

    r.set_rectangle(x_max - x_min, y_max - y_min, x_min, y_min,
                    static_cast<int>(componentIndex));

    return r;
}

static RectangleList
calculateBoundingRectanglesOfComponents(const ogdf::GraphAttributes &GA,
                                        const ComponentNodes &nodesInCC,
                                        double graphLayoutComponentSeparation) {
    const size_t numCCs = nodesInCC.size();
    RectangleList R;

    for (size_t i = 0; i < numCCs; ++i) {
        auto r = calculateBoundingRectangle(GA, nodesInCC[i],
                                            graphLayoutComponentSeparation, i);
        R.pushBack(r);
    }

    return R;
}

static double calculateArea(double width, double height, size_t comp_nr,
                            double aspectRatio) {
    double scaling = 1.0;
    if (comp_nr == 1) {  //calculate aspect ratio area of the rectangle
        double ratio = width / height;
        if (ratio < aspectRatio) { //scale width
            scaling = aspectRatio / ratio;
        } else { //scale height
            scaling = ratio / aspectRatio;
        }
    }
    return width * height * scaling;
}

static fmmm::Rectangle
calculateRotatedBoundingRectangle(const std::vector<ogdf::DPoint> &coords,
                                  const std::vector<double> &halfBoundaries,
                                  double cosAngle, double sinAngle,
                                  double graphLayoutComponentSeparation,
                                  size_t componentIndex) {
    const size_t n = coords.size();
    double rx = cosAngle * coords[0].m_x - sinAngle * coords[0].m_y;
    double ry = sinAngle * coords[0].m_x + cosAngle * coords[0].m_y;
    double halfB = halfBoundaries[0];
    double x_min = rx - halfB, x_max = rx + halfB;
    double y_min = ry - halfB, y_max = ry + halfB;

    for (size_t idx = 1; idx < n; ++idx) {
        rx = cosAngle * coords[idx].m_x - sinAngle * coords[idx].m_y;
        ry = sinAngle * coords[idx].m_x + cosAngle * coords[idx].m_y;
        halfB = halfBoundaries[idx];
        double act_x_min = rx - halfB, act_x_max = rx + halfB;
        double act_y_min = ry - halfB, act_y_max = ry + halfB;
        if (act_x_min < x_min) x_min = act_x_min;
        if (act_x_max > x_max) x_max = act_x_max;
        if (act_y_min < y_min) y_min = act_y_min;
        if (act_y_max > y_max) y_max = act_y_max;
    }

    const double halfSep = graphLayoutComponentSeparation / 2;
    x_min -= halfSep;
    x_max += halfSep;
    y_min -= halfSep;
    y_max += halfSep;

    fmmm::Rectangle r;
    r.set_rectangle(x_max - x_min, y_max - y_min, x_min, y_min,
                    static_cast<int>(componentIndex));
    return r;
}

static RectangleList
rotateComponentsAndCalculateBoundingRectangles(
        ogdf::GraphAttributes &GA,
        const ComponentNodes &nodesInCC,
        double graphLayoutComponentSeparation, double aspectRatio,
        int stepsForRotatingComponents = 50) {
    const size_t numCCs = nodesInCC.size();

    RectangleList R;
    std::vector<ogdf::DPoint> old_coords;
    std::vector<double> half_boundaries;

    for (size_t i = 0; i < numCCs; ++i) {
        const auto &componentNodes = nodesInCC[i];
        const size_t n = componentNodes.size();
        old_coords.resize(n);
        half_boundaries.resize(n);

        for (size_t idx = 0; idx < n; ++idx) {
            ogdf::node v = componentNodes[idx];
            old_coords[idx] = GA.point(v);
            half_boundaries[idx] = std::max(GA.width(v) / 2, GA.height(v) / 2);
        }

        //init r_best, best_area and best rotation step
        fmmm::Rectangle r_best = calculateBoundingRectangle(GA, componentNodes,
                                                            graphLayoutComponentSeparation, i);
        double best_area = calculateArea(r_best.get_width(), r_best.get_height(),
                                         numCCs, aspectRatio);
        int best_step = 0;
        double best_cos = 1.0;
        double best_sin = 0.0;

        // Try candidate rotations in-register without touching GA until the winner is known.
        for (int j = 1; j <= stepsForRotatingComponents; j++) {
            double angle = ogdf::Math::pi_2 * (double(j) / double(stepsForRotatingComponents + 1));
            double sin_j = sin(angle);
            double cos_j = cos(angle);

            fmmm::Rectangle r_act = calculateRotatedBoundingRectangle(
                    old_coords, half_boundaries, cos_j, sin_j,
                    graphLayoutComponentSeparation, i);
            double act_area = calculateArea(r_act.get_width(), r_act.get_height(),
                                            numCCs, aspectRatio);

            double act_area_PI_half_rotated = 0.0;
            if (numCCs == 1)
                act_area_PI_half_rotated = calculateArea(r_act.get_height(),
                                                         r_act.get_width(),
                                                         numCCs, aspectRatio);

            // store placement of the nodes with minimal area (in case that
            // number_of_components >1) else store placement with minimal aspect ratio area
            if (act_area < best_area) {
                r_best = r_act;
                best_area = act_area;
                best_step = j;
                best_cos = cos_j;
                best_sin = sin_j;
            } else if ((numCCs == 1) && (act_area_PI_half_rotated <
                                         best_area)) { //test if rotating further with PI_half would be an improvement
                r_best = r_act;
                best_area = act_area_PI_half_rotated;
                best_step = j;
                best_cos = cos_j;
                best_sin = sin_j;
                //the needed rotation step follows in the next if statement
            }
        }

        //tipp the smallest rectangle over by angle PI/2 around the origin if it makes the
        //aspect_ratio of r_best more similar to the desired aspect_ratio
        double ratio = r_best.get_width() / r_best.get_height();
        const bool tipOver = (aspectRatio < 1 && ratio > 1) || (aspectRatio >= 1 && ratio < 1);
        if (tipOver) {
            ogdf::DPoint new_dlc;
            new_dlc.m_x = r_best.get_old_dlc_position().m_y * (-1) - r_best.get_height();
            new_dlc.m_y = r_best.get_old_dlc_position().m_x;

            double new_width = r_best.get_height();
            double new_height = r_best.get_width();
            r_best.set_width(new_width);
            r_best.set_height(new_height);
            r_best.set_old_dlc_position(new_dlc);
        }

        // Write the winning rotated (and optionally tipped) coordinates once.
        if (best_step != 0 || tipOver) {
            for (size_t idx = 0; idx < n; ++idx) {
                double x = old_coords[idx].m_x;
                double y = old_coords[idx].m_y;
                if (best_step != 0) {
                    double rx = best_cos * x - best_sin * y;
                    double ry = best_sin * x + best_cos * y;
                    x = rx;
                    y = ry;
                }
                if (tipOver) {
                    double tx = y * (-1);
                    double ty = x;
                    x = tx;
                    y = ty;
                }
                ogdf::node v = componentNodes[idx];
                GA.x(v) = x;
                GA.y(v) = y;
            }
        }

        R.pushBack(r_best);
    }

    return R;
}

struct SkylineSegment {
    double x;
    double y;
    double width;
};

static bool packRectanglesSkylineForWidth(const std::vector<fmmm::Rectangle> &sortedRects,
                                          double binWidth,
                                          bool allowTipOver,
                                          std::vector<fmmm::Rectangle> &placed,
                                          double &outWidth,
                                          double &outHeight) {
    std::vector<SkylineSegment> skyline;
    skyline.reserve(sortedRects.size() * 2);
    skyline.push_back({0.0, 0.0, binWidth});

    placed.clear();
    placed.reserve(sortedRects.size());
    outWidth = 0.0;
    outHeight = 0.0;

    constexpr double eps = 1e-9;

    auto findBestPlacement = [&](double rw, double rh, double &bestX, double &bestY) -> bool {
        if (rw > binWidth + eps)
            return false;
        bool found = false;
        double minTop = std::numeric_limits<double>::infinity();
        double minY = std::numeric_limits<double>::infinity();
        const size_t nSeg = skyline.size();
        for (size_t i = 0; i < nSeg; ++i) {
            const double x = skyline[i].x;
            if (x + rw > binWidth + eps)
                break;
            double y = skyline[i].y;
            double rem = rw;
            size_t j = i;
            while (rem > eps && j < nSeg) {
                if (skyline[j].y > y)
                    y = skyline[j].y;
                rem -= skyline[j].width;
                ++j;
            }
            if (rem <= eps) {
                const double top = y + rh;
                if (y < minY - eps || (std::abs(y - minY) <= eps && top < minTop - eps)) {
                    minY = y;
                    minTop = top;
                    bestX = x;
                    bestY = y;
                    found = true;
                }
            }
        }
        return found;
    };

    std::vector<SkylineSegment> nextSkyline;
    nextSkyline.reserve(sortedRects.size() * 2);

    for (const fmmm::Rectangle &orig : sortedRects) {
        const double w0 = orig.get_width();
        const double h0 = orig.get_height();

        double x0 = 0.0, y0 = 0.0;
        const bool ok0 = findBestPlacement(w0, h0, x0, y0);

        double x1 = 0.0, y1 = 0.0;
        bool ok1 = false;
        if (allowTipOver && std::abs(w0 - h0) > eps)
            ok1 = findBestPlacement(h0, w0, x1, y1);

        if (!ok0 && !ok1)
            return false;

        bool useTipped = false;
        if (!ok0) {
            useTipped = true;
        } else if (ok1) {
            const double top0 = y0 + h0;
            const double top1 = y1 + w0;
            if (top1 < top0 - eps || (std::abs(top1 - top0) <= eps && y1 < y0 - eps))
                useTipped = true;
        }

        fmmm::Rectangle r = orig;
        double px = x0, py = y0, pw = w0, ph = h0;
        if (useTipped) {
            px = x1;
            py = y1;
            pw = h0;
            ph = w0;
            ogdf::DPoint newDlc;
            newDlc.m_x = -r.get_old_dlc_position().m_y - r.get_height();
            newDlc.m_y = r.get_old_dlc_position().m_x;
            r.set_width(pw);
            r.set_height(ph);
            r.set_old_dlc_position(newDlc);
            r.tipp_over();
        }

        r.set_new_dlc_position(ogdf::DPoint(px, py));
        placed.push_back(r);

        const double newTop = py + ph;
        if (px + pw > outWidth)
            outWidth = px + pw;
        if (newTop > outHeight)
            outHeight = newTop;

        // Update skyline segments over [px, px + pw].
        nextSkyline.clear();
        const double pEnd = px + pw;
        bool inserted = false;
        for (const auto &seg : skyline) {
            const double sEnd = seg.x + seg.width;
            if (sEnd <= px + eps) {
                nextSkyline.push_back(seg);
            } else if (seg.x >= pEnd - eps) {
                if (!inserted) {
                    nextSkyline.push_back({px, newTop, pw});
                    inserted = true;
                }
                nextSkyline.push_back(seg);
            } else {
                if (seg.x < px - eps)
                    nextSkyline.push_back({seg.x, seg.y, px - seg.x});
                if (!inserted) {
                    nextSkyline.push_back({px, newTop, pw});
                    inserted = true;
                }
                if (sEnd > pEnd + eps)
                    nextSkyline.push_back({pEnd, seg.y, sEnd - pEnd});
            }
        }
        if (!inserted)
            nextSkyline.push_back({px, newTop, pw});

        // Merge adjacent skyline segments with equal height.
        skyline.clear();
        for (const auto &seg : nextSkyline) {
            if (!skyline.empty() && std::abs(skyline.back().y - seg.y) <= 1e-6) {
                skyline.back().width += seg.width;
            } else {
                skyline.push_back(seg);
            }
        }
    }

    return true;
}

static bool packRectanglesSkyline(const RectangleList &inputR,
                                  double aspectRatio,
                                  RectangleList &outR,
                                  double &outAspectRatioArea,
                                  double &outBoundingArea) {
    if (inputR.empty())
        return false;

    std::vector<fmmm::Rectangle> baseRects;
    baseRects.reserve(static_cast<size_t>(inputR.size()));
    double sumArea = 0.0;
    double maxWidth = 0.0;
    double minSideMax = 0.0;
    for (const auto &r : inputR) {
        baseRects.push_back(r);
        sumArea += r.get_width() * r.get_height();
        maxWidth = std::max(maxWidth, r.get_width());
        minSideMax = std::max(minSideMax, std::min(r.get_width(), r.get_height()));
    }

    const double idealWidth = std::sqrt(sumArea * aspectRatio);
    const double multipliers[] = {0.95, 1.00, 1.05, 1.10, 1.15, 1.20, 1.25};

    bool foundAny = false;
    outAspectRatioArea = std::numeric_limits<double>::infinity();
    outBoundingArea = std::numeric_limits<double>::infinity();
    std::vector<fmmm::Rectangle> bestPlaced;
    std::vector<fmmm::Rectangle> candidatePlaced;

    for (int sortMode = 0; sortMode < 3; ++sortMode) {
        std::vector<fmmm::Rectangle> sorted = baseRects;
        std::sort(sorted.begin(), sorted.end(), [sortMode](const fmmm::Rectangle &a, const fmmm::Rectangle &b) {
            double ka = 0.0, kb = 0.0;
            if (sortMode == 0) {
                ka = a.get_width() * a.get_height();
                kb = b.get_width() * b.get_height();
            } else if (sortMode == 1) {
                ka = a.get_height();
                kb = b.get_height();
            } else {
                ka = std::max(a.get_width(), a.get_height());
                kb = std::max(b.get_width(), b.get_height());
            }
            if (ka != kb)
                return ka > kb;
            return a.get_component_index() < b.get_component_index();
        });

        for (bool allowTip : {false, true}) {
            const double minBinW = allowTip ? minSideMax : maxWidth;
            for (double mult : multipliers) {
                const double binW = std::max(minBinW, idealWidth * mult);
                double W = 0.0, H = 0.0;
                if (!packRectanglesSkylineForWidth(sorted, binW, allowTip, candidatePlaced, W, H))
                    continue;
                if (W <= 0.0 || H <= 0.0)
                    continue;
                const double boundingArea = W * H;
                const double arArea = calculateArea(W, H, 1, aspectRatio);
                if (arArea < outAspectRatioArea ||
                    (arArea == outAspectRatioArea && boundingArea < outBoundingArea)) {
                    outAspectRatioArea = arArea;
                    outBoundingArea = boundingArea;
                    bestPlaced = candidatePlaced;
                    foundAny = true;
                }
            }
        }
    }

    if (!foundAny)
        return false;

    outR.clear();
    for (const auto &r : bestPlaced)
        outR.pushBack(r);
    return true;
}

static void reassembleDrawings(ogdf::GraphAttributes &GA,
                               double graphLayoutComponentSeparation, double aspectRatio,
                               const ComponentNodes &nodesInCC,
                               int stepsForRotatingComponents = 50) {
#if 0
    auto R =
            calculateBoundingRectanglesOfComponents(GA, nodesInCC,
                                                    graphLayoutComponentSeparation);
#else
    auto R =
            rotateComponentsAndCalculateBoundingRectangles(GA, nodesInCC,
                                                           graphLayoutComponentSeparation, aspectRatio,
                                                           stepsForRotatingComponents);
#endif

    // Evaluate MAARPacking strategies and (for moderately-sized component counts)
    // 2D Skyline packing, keeping the packing with the smallest aspect-ratio area
    // (tie-breaking on bounding area). Skyline stacks shorter components vertically
    // into unused shelf space instead of leaving wide white bands on the right.
    RectangleList bestR;
    double bestAspectRatioArea = std::numeric_limits<double>::infinity();
    double bestBoundingArea = std::numeric_limits<double>::infinity();

    const std::pair<ogdf::FMMMOptions::PreSort, ogdf::FMMMOptions::TipOver> strategies[] = {
        {ogdf::FMMMOptions::PreSort::DecreasingHeight, ogdf::FMMMOptions::TipOver::NoGrowingRow},
        {ogdf::FMMMOptions::PreSort::DecreasingWidth, ogdf::FMMMOptions::TipOver::NoGrowingRow},
        {ogdf::FMMMOptions::PreSort::DecreasingHeight, ogdf::FMMMOptions::TipOver::Always},
        {ogdf::FMMMOptions::PreSort::DecreasingWidth, ogdf::FMMMOptions::TipOver::Always},
    };

    const size_t numStrategies = (nodesInCC.size() > 1) ? std::size(strategies) : 1;
    for (size_t s = 0; s < numStrategies; ++s) {
        RectangleList candidateR = R;
        double aspect_ratio_area = 0.0;
        double bounding_rectangles_area = 0.0;
        fmmm::MAARPacking().pack_rectangles_using_Best_Fit_strategy(
                candidateR, aspectRatio,
                strategies[s].first, strategies[s].second,
                aspect_ratio_area, bounding_rectangles_area);
        if (aspect_ratio_area < bestAspectRatioArea ||
            (aspect_ratio_area == bestAspectRatioArea && bounding_rectangles_area < bestBoundingArea)) {
            bestAspectRatioArea = aspect_ratio_area;
            bestBoundingArea = bounding_rectangles_area;
            bestR = std::move(candidateR);
        }
    }

    if (nodesInCC.size() > 1) {
        RectangleList skylineR;
        double aspect_ratio_area = 0.0;
        double bounding_rectangles_area = 0.0;
        if (packRectanglesSkyline(R, aspectRatio, skylineR, aspect_ratio_area, bounding_rectangles_area)) {
            if (aspect_ratio_area < bestAspectRatioArea ||
                (aspect_ratio_area == bestAspectRatioArea && bounding_rectangles_area < bestBoundingArea)) {
                bestAspectRatioArea = aspect_ratio_area;
                bestBoundingArea = bounding_rectangles_area;
                bestR = std::move(skylineR);
            }
        }
    }

    R = std::move(bestR);

    for (const auto &r: R) {
        int i = r.get_component_index();
        if (r.is_tipped_over()) {
            // calculate tipped coordinates of the nodes
            for (auto v: nodesInCC[i]) {
                ogdf::DPoint tipped_pos(-GA.y(v), GA.x(v));
                GA.x(v) = tipped_pos.m_x;
                GA.y(v) = tipped_pos.m_y;
            }
        }

        for (auto v: nodesInCC[i]) {
            ogdf::DPoint newpos = GA.point(v);
            newpos += r.get_new_dlc_position();
            newpos -= r.get_old_dlc_position();
            GA.x(v) = newpos.m_x;
            GA.y(v) = newpos.m_y;
        }
    }
}

GraphLayout GraphLayoutWorker::layoutGraph(const AssemblyGraph &graph) {
    ogdf::Graph G;
    ogdf::EdgeArray<double> edgeLengths(G);
    ogdf::GraphAttributes GA(G,
                             ogdf::GraphAttributes::nodeGraphics | ogdf::GraphAttributes::edgeGraphics);
    OGDFGraphLayout layout(graph);
    buildGraph(G, GA, edgeLengths, layout, m_useLinearLayout);

    //first we split the graph into its components
    ogdf::NodeArray<int> componentNumber(G);
    const size_t numberOfComponents = static_cast<size_t>(connectedComponents(G, componentNumber));
    if (numberOfComponents == 0)
        return GraphLayout(graph);

    std::vector<size_t> nodeCounts(numberOfComponents, 0);
    for (auto v : G.nodes)
        ++nodeCounts[componentNumber[v]];

    ComponentNodes nodesInCC(numberOfComponents);
    for (size_t i = 0; i < numberOfComponents; ++i)
        nodesInCC[i].reserve(nodeCounts[i]);
    for (auto v : G.nodes)
        nodesInCC[componentNumber[v]].push_back(v);

    std::vector<size_t> edgeCounts(numberOfComponents, 0);
    for (auto e : G.edges)
        ++edgeCounts[componentNumber[e->source()]];

    ComponentEdges edgesInCC(numberOfComponents);
    for (size_t i = 0; i < numberOfComponents; ++i)
        edgesInCC[i].reserve(edgeCounts[i]);
    for (auto e : G.edges)
        edgesInCC[componentNumber[e->source()]].push_back(e);

    // Threshold is in graph nodes (segments), not OGDF polyline points.
    // Count each segment once even when both orientations are drawn.
    std::vector<size_t> graphNodeCounts(numberOfComponents, 0);
    for (const auto &entry : layout) {
        OrientedNode node = entry.first;
        if (entry.second.empty())
            continue;
        if (!node.isPositiveNode() && layout.contains(node.reverse()))
            continue;
        ++graphNodeCounts[static_cast<size_t>(componentNumber[entry.second.front()])];
    }

    const bool canUseFMME = m_useFastLargeComponentLayout && !m_useLinearLayout;
    const size_t fmmeThreshold = static_cast<size_t>(std::max(1, m_fastLayoutComponentThreshold));

    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_state.clear();
        m_state.reserve(numberOfComponents);
        for (size_t i = 0; i < numberOfComponents; ++i) {
            if (canUseFMME && graphNodeCounts[i] >= fmmeThreshold) {
                m_state.emplace_back(new FMMEGraphLayout(m_graphLayoutQuality,
                                                         m_useLinearLayout,
                                                         m_graphLayoutComponentSeparation,
                                                         m_aspectRatio,
                                                         m_layoutSeed,
                                                         &m_cancelled));
            } else {
                m_state.emplace_back(new FMMGraphLayout(m_graphLayoutQuality,
                                                        m_useLinearLayout,
                                                        m_graphLayoutComponentSeparation,
                                                        m_aspectRatio,
                                                        m_layoutSeed));
            }
            m_state.back()->init();
        }
        if (m_cancelled.load(std::memory_order_relaxed)) {
            for (auto &layouter : m_state)
                layouter->cancel();
        }
    }

    // Pre-allocate once; components have disjoint node sets, so concurrent
    // writes to distinct entries are race-free without touching G's registry.
    ogdf::NodeArray<ogdf::node> origToCopy(G, nullptr);

    // Progress is (value, max): layout work is weighted by OGDF node count,
    // followed by one step each for packing and finalizing.
    ProgressTracker tracker(static_cast<uint64_t>(G.numberOfNodes()),
                            [this](int value, int max, const QString &message) {
                                emit progress(value, max, message);
                            });
    tracker.stage(QStringLiteral("Laying out graph..."), 0);

    auto layOutComponent = [&](size_t componentIdx) {
        if (m_cancelled.load(std::memory_order_relaxed))
            return;

        const auto &componentNodes = nodesInCC[componentIdx];
        const auto &componentEdges = edgesInCC[componentIdx];
        ComponentProgress componentProgress(&tracker, componentNodes.size());

        ogdf::Graph cG;
        ogdf::GraphAttributes cGA(cG, GA.attributes());
        ogdf::EdgeArray<double> cedgeLengths(cG);

        for (ogdf::node v : componentNodes) {
            ogdf::node cv = cG.newNode();
            origToCopy[v] = cv;
            cGA.x(cv) = GA.x(v);
            cGA.y(cv) = GA.y(v);
            cGA.width(cv) = GA.width(v);
            cGA.height(cv) = GA.height(v);
        }

        for (ogdf::edge e : componentEdges) {
            ogdf::edge ce = cG.newEdge(origToCopy[e->source()], origToCopy[e->target()]);
            cedgeLengths[ce] = edgeLengths[e];
        }

        m_state[componentIdx]->run(cGA, cedgeLengths, &componentProgress);
        componentProgress.finish();

        for (ogdf::node v : componentNodes) {
            ogdf::node cv = origToCopy[v];
            GA.x(v) = cGA.x(cv);
            GA.y(v) = cGA.y(cv);
        }
    };

    // OGDF's RNG is thread_local (see thirdparty/ogdf/src/ogdf/basic/basic.cpp),
    // and each component layouter reseeds at the start of run(), so a fixed seed
    // gives the same layout per component regardless of thread or scheduling order.
    // Largest components are processed first. Large FMME components parallelize
    // internally across cores, so we run them sequentially to avoid oversubscription,
    // and then run remaining FMMM components in parallel via QtConcurrent.
    std::vector<size_t> componentOrder(numberOfComponents);
    std::iota(componentOrder.begin(), componentOrder.end(), size_t{0});
    std::sort(componentOrder.begin(), componentOrder.end(),
              [&](size_t a, size_t b) {
                  return nodesInCC[a].size() > nodesInCC[b].size();
              });

    std::vector<size_t> largeComponents;
    std::vector<size_t> smallComponents;
    for (size_t idx : componentOrder) {
        if (canUseFMME && graphNodeCounts[idx] >= fmmeThreshold)
            largeComponents.push_back(idx);
        else
            smallComponents.push_back(idx);
    }

    for (size_t idx : largeComponents) {
        if (m_cancelled.load(std::memory_order_relaxed))
            break;
        layOutComponent(idx);
    }

    for (size_t idx : smallComponents) {
        if (m_cancelled.load(std::memory_order_relaxed))
            break;
        auto future = QtConcurrent::run(layOutComponent, idx);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_taskSynchronizer.addFuture(future);
    }
    m_taskSynchronizer.waitForFinished();

    tracker.stage(QStringLiteral("Packing components..."), tracker.total());
    reassembleDrawings(GA,
                       m_graphLayoutComponentSeparation, m_aspectRatio,
                       nodesInCC,
                       m_cancelled.load(std::memory_order_relaxed) ? 0 : 50);
    tracker.stage(QStringLiteral("Finalizing..."), tracker.total() + 1);

    GraphLayout res(graph);
    for (const auto & entry : layout) {
        for (ogdf::node node : entry.second) {
            res.add(entry.first, { GA.x(node), GA.y(node) });
        }
    }
    // In double mode add layout for the reverse-complement nodes (in opposite direction)
    for (const auto & entry : layout) {
        OrientedNode rcNode = entry.first.reverse();
        // A palindrome is its own reverse. Appending the reversed points
        // would write them onto the same layout key.
        if (rcNode == entry.first || !rcNode.isDrawn())
            continue;
        for (auto rIt = entry.second.rbegin(); rIt != entry.second.rend(); ++rIt)
            res.add(rcNode, { GA.x(*rIt), GA.y(*rIt) });
    }

    return res;
}

[[maybe_unused]] void GraphLayoutWorker::cancelLayout() {
    m_cancelled.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(m_stateMutex);
    for (auto &layouter : m_state)
        layouter->cancel();
    for (auto & future : m_taskSynchronizer.futures())
        future.cancel();
}
