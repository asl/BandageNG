// Copyright 2023 Anton Korobeynikov

// This file is part of Bandage-NG

// Bandage-NG is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// Bandage-NG is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with Bandage.  If not, see <http://www.gnu.org/licenses/>.


#include "layout.h"
#include "commoncommandlinefunctions.h"

#include "graph/assemblygraph.h"

#include "graphsearch/graphsearch.h"

#include "program/globals.h"
#include "program/settings.h"

#include "layout/graphlayout.h"
#include "layout/graphlayoutworker.h"
#include "layout/io.h"

#include <vector>

#include <CLI/CLI.hpp>

CLI::App *addLayoutSubcommand(CLI::App &app, LayoutCmd &cmd) {
    auto *layout = app.add_subcommand("layout", "Layout the graph");
    layout->add_option("<graph>", cmd.m_graph, "A graph file of any type supported by Bandage")
            ->required()->check(CLI::ExistingFile);
    layout->add_option("<layout>", cmd.m_layout, "The layout file to be created (must end with .tsv or .layout)")
            ->required();
    layout->add_flag("--progress", cmd.m_progress, "Report layout progress on stderr");

    return layout;
}

int handleLayoutCmd(QApplication *app,
                   const CLI::App &cli, const LayoutCmd &cmd) {
    auto layoutFileExtension = cmd.m_layout.extension();
    bool isTSV;

    QTextStream out(stdout);
    QTextStream err(stderr);
    if (layoutFileExtension == ".tsv")
        isTSV = true;
    else if (layoutFileExtension == ".layout")
        isTSV = false;
    else {
        outputText("Bandage-NG error: the output filename must end in .tsv or .layout", &err);
        return 1;
    }

    QString inputFile = QString::fromStdString(cmd.m_graph.generic_string());
    if (!loadAssemblyGraph(inputFile, err))
        return 1;

    if (cli.count("--query")) {
        if (!g_graphSearch->ready()) {
            err << g_graphSearch->lastError() << Qt::endl;
            return 1;
        }

        QString searchError = g_graphSearch->doAutoGraphSearch(*g_assemblyGraph,
                                                              g_settings->queryFilename,
                                                              false, /* include paths */
                                                              g_settings->searchParameters);
        if (!searchError.isEmpty()) {
            err << searchError << Qt::endl;
            return 1;
        }
    }

    auto scope = graph::scope(g_settings->graphScope,
                              g_settings->startingNodes,
                              g_settings->minDepthRange, g_settings->maxDepthRange,
                              &g_graphSearch->queries(), "all",
                              g_settings->startingPaths, g_settings->nodeDistance,
                              g_settings->startingWalks, g_settings->startingRegion);
    auto startingNodes = graph::getStartingNodes(*g_assemblyGraph, scope);
    if (!startingNodes) {
        writeTextError(err, startingNodes.takeError());
        return 1;
    }

    g_assemblyGraph->markNodesToDraw(scope, *startingNodes);

    GraphLayoutWorker worker(g_settings->graphLayoutQuality,
                             g_settings->linearLayout,
                             g_settings->componentSeparation,
                             1.333333,
                             g_settings->graphLayoutSeed,
                             g_settings->useFastLargeComponentLayout,
                             g_settings->fastLayoutComponentThreshold);
    if (cmd.m_progress)
        attachLayoutProgress(worker, err);
    GraphLayoutStorage layout = worker.layoutGraph(*g_assemblyGraph);

    auto outputFile = QString::fromStdString(cmd.m_layout.generic_string());
    bool success = (isTSV ?
                    layout::io::saveTSV(outputFile, layout) :
                    layout::io::save(outputFile, layout));
    
    if (!success) {
        out << "There was an error writing the layout to " << outputFile << Qt::endl;
        return 1;
    }

    return 0;
}
