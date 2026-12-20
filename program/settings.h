//Copyright 2017 Ryan Wick

//This file is part of Bandage

//Bandage is free software: you can redistribute it and/or modify
//it under the terms of the GNU General Public License as published by
//the Free Software Foundation, either version 3 of the License, or
//(at your option) any later version.

//Bandage is distributed in the hope that it will be useful,
//but WITHOUT ANY WARRANTY; without even the implied warranty of
//MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//GNU General Public License for more details.

//You should have received a copy of the GNU General Public License
//along with Bandage.  If not, see <http://www.gnu.org/licenses/>.


#ifndef SETTINGS_H
#define SETTINGS_H

#include "globals.h"
#include "scinot.h"
#include "colormap.h"
#include "graph/graphscope.h"
#include "graphsearch/graphsearch.h"

// FIXME: This needs to be properly factored out
#include "graph/nodecolorer.h"

#include <QColor>
#include <QFont>
#include <QString>
#include <set>
#include <unordered_map>

class INodeColorer;

class IntSetting
{
public:
    IntSetting(int v, int minimum, int maximum, bool isOn = true) {val = v; min = minimum; max = maximum; on = isOn;}
    IntSetting() {val = 0; min = 0; max = 0;}
    int val, min, max;
    bool on;
    operator int() const {return val;}
    IntSetting & operator=(int newVal) {val = newVal; return *this;}
    bool inRange(int v) const {return v >= min && v <= max;}
};

class FloatSetting
{
public:
    FloatSetting(double v, double minimum, double maximum, bool isOn = true) {val = v; min = minimum; max = maximum; on = isOn;}
    FloatSetting() {val = 0.0; min = 0.0; max = 0.0;}
    double val, min, max;
    bool on;
    operator double() const {return val;}
    FloatSetting & operator=(double newVal) {val = newVal; return *this;}
    bool inRange(double v) const {return v >= min && v <= max;}
};

class SciNotSetting
{
public:
    SciNotSetting(SciNot v, SciNot minimum, SciNot maximum, bool isOn = true) {val = v; min = minimum; max = maximum; on = isOn;}
    SciNotSetting()
            : SciNotSetting(0.0, 0.0, 0.0) {}

    SciNot val, min, max;
    bool on;
    operator SciNot() const {return val;}
    SciNotSetting & operator=(SciNot newVal) {val = newVal; return *this;}
    bool inRange(SciNot v) const {return v >= min && v <= max;}
};

using AnnotationGroupId = int;
using ViewId = int;

struct AnnotationSetting {
    bool showText = false;
    std::set<ViewId> viewsToShow;
};

using AnnotationSettings = std::unordered_map<AnnotationGroupId, AnnotationSetting>;

enum NodeLengthMode {AUTO_NODE_LENGTH, MANUAL_NODE_LENGTH};
enum NodeDragging {ONE_PIECE, NEARBY_PIECES, ALL_PIECES, NO_DRAGGING};

class Settings
{
public:
    Settings();

    bool doubleMode;

    NodeLengthMode nodeLengthMode;
    double autoNodeLengthPerMegabase;
    FloatSetting manualNodeLengthPerMegabase;
    double meanNodeLength;
    double minTotalGraphLength;
    IntSetting graphLayoutQuality;
    bool linearLayout;
    // -1 uses a time-based seed for each layout call. Zero and above are fixed.
    int graphLayoutSeed;
    bool useFastLargeComponentLayout;
    // Graph nodes (segments) per connected component, not OGDF polyline points.
    IntSetting fastLayoutComponentThreshold;
    FloatSetting minimumNodeLength;
    FloatSetting edgeLength;
    FloatSetting doubleModeNodeSeparation;
    FloatSetting nodeSegmentLength;
    FloatSetting componentSeparation;

    FloatSetting averageNodeWidth;
    FloatSetting depthEffectOnWidth;
    FloatSetting depthPower;

    bool jumpsAsLinks;
    FloatSetting edgeWidth;
    FloatSetting linkWidth;
    FloatSetting outlineThickness;
    double selectionThickness;
    bool arrowheadsInSingleMode;
    FloatSetting textOutlineThickness;

    int rainbowPartsPerQuery;

    GraphScope graphScope;
    IntSetting nodeDistance;
    bool startingNodesExactMatch;
    QString startingNodes;
    QString startingPaths;
    QString startingWalks;
    QString startingRegion;
    IntSetting regionContextBp;
    int regionSnarlMode = 0;
    int maxDirectGbzNodes = 200000;
    int maxSliceNodes = 500000;
    QString queryFilename;
    search::GraphSearchKind graphSearcher = search::BLAST;
    // True when CLI --scope aroundblast was used (compat alias; requires BLAST).
    bool aroundBlastScopeAlias = false;
    QString csvFilename;
    QString unnamedQueryDefaultName;
    QString blastAnnotationGroupName;
    QString bedAnnotationGroupName;

    double minZoom;
    double minZoomOnGraphDraw;
    double maxZoom;
    double maxAutomaticZoom;
    double zoomFactor;
    double textZoomScaleFactor; // 1.0 = text size constant, regardless of zoom.  0.0 = text size changes exactly with zoom.

    double dragStrength;

    bool displayNodeCustomLabels;
    bool displayNodeNames;
    bool displayNodeLengths;
    bool displayNodeDepth;
    bool displayNodeCsvData;
    int  displayNodeCsvDataCol;
    QFont labelFont;
    bool textOutline;
    bool antialiasing;
    bool positionTextNodeCentre;

    NodeDragging nodeDragging;

    QColor edgeColour;
    QColor outlineColour;
    QColor selectionColour;
    QColor textColour;
    QColor textOutlineColour;

    // FIXME: This does not belong here!
    void initializeColorer(NodeColorScheme scheme);
    std::shared_ptr<INodeColorer> nodeColorer;
    QColor uniformPositiveNodeColour;
    QColor uniformNegativeNodeColour;
    QColor uniformNodeSpecialColour;

    IntSetting randomColourPositiveOpacity;
    IntSetting randomColourNegativeOpacity;
    IntSetting randomColourPositiveSaturation;
    IntSetting randomColourNegativeSaturation;
    IntSetting randomColourPositiveLightness;
    IntSetting randomColourNegativeLightness;

    IntSetting contiguitySearchSteps;
    QColor contiguousStrandSpecificColour;
    QColor contiguousEitherStrandColour;
    QColor maybeContiguousColour;
    QColor notContiguousColour;
    QColor contiguityStartingColour;

    QColor grayColor;

    bool autoDepthValue;
    FloatSetting lowDepthValue;
    FloatSetting highDepthValue;
    ColorMap colorMap;

    QColor pathHighlightShadingColour;
    QColor pathHighlightOutlineColour;

    QColor defaultCustomNodeColour;

    //These specify the range of overlaps to look for when Bandage determines
    //edge overlaps automatically.
    int minAutoFindEdgeOverlap;
    int maxAutoFindEdgeOverlap;

    //These control how Bandage finds the best path in the graph to represent
    //each query after a graph search.  Some of these settings can be turned on
    //and off and therefore have a corresponding bool value.
    IntSetting maxHitsForQueryPath;
    IntSetting maxQueryPathNodes;
    FloatSetting minQueryCoveredByPath;
    FloatSetting minQueryCoveredByHits;
    FloatSetting minMeanHitIdentity;
    SciNotSetting maxEValueProduct;
    FloatSetting minLengthPercentage;
    FloatSetting maxLengthPercentage;
    IntSetting minLengthBaseDiscrepancy;
    IntSetting maxLengthBaseDiscrepancy;

    // Extra parameters passed to the active graph searcher.
    QString searchParameters;

    // Optional query-hit filters. Not all apply to every searcher:
    // alignment length / query coverage are used by BLAST, Minimap2, HMMER,
    // DIAMOND, and MMseqs2; identity is used by BLAST, DIAMOND, and MMseqs2;
    // e-value and bit score are used by BLAST, HMMER, DIAMOND, and MMseqs2.
    IntSetting alignmentLengthFilter;
    FloatSetting queryCoverageFilter;
    FloatSetting identityFilter;
    SciNotSetting evalueFilter;
    FloatSetting bitScoreFilter;

    //These are used for the 'Depth range' graph scope.
    FloatSetting minDepthRange;
    FloatSetting maxDepthRange;

    //This controls annotations drawing.
    AnnotationSettings annotationsSettings;

    // Backward compatibility for selecting query-hit annotation defaults from CLI (--blasthits).
    // To be removed when a general approach is implemented.
    AnnotationSetting defaultQueryHitAnnotationSetting;
};

#endif // SETTINGS_H
