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
#include "graph/assemblygraph.h"
#include "graph/debruijnnode.h"
#include "graph/debruijnedge.h"

#include "program/settings.h"

#include "ogdf/basic/Graph.h"
#include "ogdf/basic/GraphAttributes.h"
#include "ogdf/basic/Math.h"
#include "ogdf/basic/simple_graph_alg.h"
#include "ogdf/energybased/FMMMLayout.h"
#include "ogdf/energybased/fmmm/FMMMOptions.h"
#include "ogdf/energybased/fmmm/MAARPacking.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <numeric>
#include <vector>

#include <QFutureSynchronizer>
#include <QtConcurrent>

#include <ctime>
#include <unordered_set>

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
    virtual void run(ogdf::GraphAttributes &GA, const ogdf::EdgeArray<double> &edges) = 0;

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

    void run(ogdf::GraphAttributes &GA, const ogdf::EdgeArray<double> &edges) override {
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

GraphLayoutWorker::GraphLayoutWorker(int graphLayoutQuality, bool useLinearLayout,
                                     double graphLayoutComponentSeparation, double aspectRatio,
                                     int layoutSeed)
        : m_graphLayoutQuality(graphLayoutQuality),
          m_useLinearLayout(useLinearLayout),
          m_graphLayoutComponentSeparation(graphLayoutComponentSeparation),
          m_aspectRatio(aspectRatio),
          m_layoutSeed(layoutSeed) {}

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

static void reassembleDrawings(ogdf::GraphAttributes &GA,
                               double graphLayoutComponentSeparation, double aspectRatio,
                               const ComponentNodes &nodesInCC) {
#if 0
    auto R =
            calculateBoundingRectanglesOfComponents(GA, nodesInCC,
                                                    graphLayoutComponentSeparation);
#else
    auto R =
            rotateComponentsAndCalculateBoundingRectangles(GA, nodesInCC,
                                                           graphLayoutComponentSeparation, aspectRatio);
#endif

    double aspect_ratio_area, bounding_rectangles_area;
    fmmm::MAARPacking().pack_rectangles_using_Best_Fit_strategy(R, aspectRatio,
                                                                ogdf::FMMMOptions::PreSort::DecreasingHeight,
                                                                ogdf::FMMMOptions::TipOver::NoGrowingRow,
                                                                aspect_ratio_area, bounding_rectangles_area);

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

    for (size_t i = 0; i < numberOfComponents; ++i) {
        m_state.emplace_back(new FMMGraphLayout(m_graphLayoutQuality,
                                               m_useLinearLayout,
                                               m_graphLayoutComponentSeparation,
                                               m_aspectRatio,
                                               m_layoutSeed));
        m_state.back()->init();
    }

    // Pre-allocate once; components have disjoint node sets, so concurrent
    // writes to distinct entries are race-free without touching G's registry.
    ogdf::NodeArray<ogdf::node> origToCopy(G, nullptr);

    auto layOutComponent = [&](size_t componentIdx) {
        const auto &componentNodes = nodesInCC[componentIdx];
        const auto &componentEdges = edgesInCC[componentIdx];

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

        m_state[componentIdx]->run(cGA, cedgeLengths);

        for (ogdf::node v : componentNodes) {
            ogdf::node cv = origToCopy[v];
            GA.x(v) = cGA.x(cv);
            GA.y(v) = cGA.y(cv);
        }
    };

    // OGDF's RNG is thread_local (see thirdparty/ogdf/src/ogdf/basic/basic.cpp),
    // and FMMMLayout reseeds at the start of each component, so a fixed seed gives
    // the same layout per component regardless of thread or scheduling order.
    // Largest components are dispatched first to keep all cores busy.
    std::vector<size_t> componentOrder(numberOfComponents);
    std::iota(componentOrder.begin(), componentOrder.end(), size_t{0});
    std::sort(componentOrder.begin(), componentOrder.end(),
              [&](size_t a, size_t b) {
                  return nodesInCC[a].size() > nodesInCC[b].size();
              });
    for (size_t idx : componentOrder) {
        m_taskSynchronizer.addFuture(
                QtConcurrent::run(layOutComponent, idx));
    }
    m_taskSynchronizer.waitForFinished();

    reassembleDrawings(GA,
                       m_graphLayoutComponentSeparation, m_aspectRatio,
                       nodesInCC);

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
    for (auto &layouter : m_state)
        layouter->cancel();
    for (auto & future : m_taskSynchronizer.futures())
        future.cancel();
}
