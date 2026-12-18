// Copyright 2017 Ryan Wick
// Copyright 2022 Anton Korobeynikov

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


#include "blastsearch.h"

#include "graphsearch/common.h"
#include "program/settings.h"

#include "graph/assemblygraph.h"

#include <QDir>
#include <QProcess>
#include <QTemporaryFile>

using namespace search;

BlastSearch::BlastSearch(const QDir &workDir, QObject *parent)
  : GraphSearch(workDir, parent) {}

bandage::Error BlastSearch::findTools() {
    if (!findProgram("makeblastdb", &m_makeblastdbCommand))
        return searchTextError("BLAST",
                               "The program makeblastdb was not found.  Please install NCBI BLAST to use this feature.");
    if (!findProgram("blastn", &m_blastnCommand))
        return searchTextError("BLAST",
                               "The program blastn was not found.  Please install NCBI BLAST to use this feature.");
    if (!findProgram("tblastn", &m_tblastnCommand))
        return searchTextError("BLAST",
                               "The program tblastn was not found.  Please install NCBI BLAST to use this feature.");

    return bandage::Error::success();
}

bandage::Error BlastSearch::buildDatabase(const AssemblyGraph &graph, bool includePaths) {
    DbBuildFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    if (m_buildDb)
        return searchTextError("BLAST database", "Building is already in progress");

    m_cancelBuildDatabase = false;

    QFile file(temporaryDir().filePath("all_nodes.fasta"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return searchTextError("BLAST database",
                               ("Failed to open: " + file.fileName()).toStdString());

    {
        QTextStream out(&file);
        for (OrientedNode node : graph.oriented_nodes()) {
            if (m_cancelBuildDatabase)
                break;
            out << node.getFasta(true, false, false);
        }
        if (m_cancelBuildDatabase)
            return searchTextError("BLAST database", "Build cancelled.");

        if (includePaths) {
            std::string key;
            for (auto it = graph.m_deBruijnGraphPaths.begin(); it != graph.m_deBruijnGraphPaths.end(); ++it) {
                if (m_cancelBuildDatabase)
                    return searchTextError("BLAST database", "Build cancelled.");

                it.key(key);
                out << it.value().getFasta(key.c_str());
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
        return searchTextError("BLAST database",
                               "Cannot build the BLAST database as this graph contains no sequences");

    QStringList makeBlastdbOptions;
    makeBlastdbOptions << "-in" << temporaryDir().filePath("all_nodes.fasta")
                       << "-dbtype" << "nucl";

    m_buildDb = new QProcess();
    m_buildDb->start(m_makeblastdbCommand, makeBlastdbOptions);

    bool finished = m_buildDb->waitForFinished(-1);
    bandage::Error result = bandage::Error::success();
    if (m_buildDb->exitCode() != 0 || !finished) {
        QString stdErr = m_buildDb->readAllStandardError();
        QString message = "There was a problem building the BLAST database";
        message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
        result = searchTextError("BLAST database", message.toStdString());
    } else if (m_cancelBuildDatabase) {
        result = searchTextError("BLAST database", "Build cancelled.");
    }

    m_buildDb->deleteLater();
    m_buildDb = nullptr;

    return result;
}

bandage::Error BlastSearch::doSearch(QString extraParameters) {
    return doSearch(queries(), extraParameters);
}

bandage::Expected<QString> BlastSearch::runOneBlastSearch(QuerySequenceType sequenceType,
                                                          const Queries &queries,
                                                          const QString &extraParameters) {
    QTemporaryFile tmpFile(temporaryDir().filePath(sequenceType == NUCLEOTIDE ?
                                                   "nucl_queries.XXXXXX.fasta" : "prot_queries.XXXXXX.fasta"));
    if (!tmpFile.open())
        return searchTextError("BLAST search", "Failed to create temporary query file");

    writeFastaQueries(tmpFile, queries, sequenceType);

    QStringList blastOptions;
    blastOptions << "-query" << tmpFile.fileName()
                 << "-db" << temporaryDir().filePath("all_nodes.fasta")
                 << "-outfmt" << "6";
    blastOptions << extraParameters.split(" ", Qt::SkipEmptyParts);

    m_doSearch = new QProcess();
    m_doSearch->start(sequenceType == NUCLEOTIDE ? m_blastnCommand : m_tblastnCommand,
                      blastOptions);

    bool finished = m_doSearch->waitForFinished(-1);
    if (m_doSearch->exitCode() != 0 || !finished) {
        bandage::Error err = m_cancelSearch
                ? searchTextError("BLAST search", "BLAST search cancelled.")
                : [&] {
                      QString stdErr = m_doSearch->readAllStandardError();
                      QString message = "There was a problem running the BLAST search";
                      message += stdErr.isEmpty() ? "." : ":\n\n" + stdErr;
                      return searchTextError("BLAST search", message.toStdString());
                  }();
        m_doSearch->deleteLater();
        m_doSearch = nullptr;
        return err;
    }

    QString blastOutput = m_doSearch->readAllStandardOutput();
    m_doSearch->deleteLater();
    m_doSearch = nullptr;

    return blastOutput;
}

bandage::Error BlastSearch::doSearch(Queries &queries, QString extraParameters) {
    GraphSearchFinishedRAII watcher(this);

    if (auto E = findTools())
        return E;

    // FIXME: Do we need proper mutex here?
    if (m_doSearch)
        return searchTextError("BLAST search", "Search is already in progress");

    m_cancelSearch = false;

    QString blastOutput;
    if (queries.getQueryCount(NUCLEOTIDE) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneBlastSearch(NUCLEOTIDE, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        blastOutput += *maybeOutput;
    }

    if (queries.getQueryCount(PROTEIN) > 0 && !m_cancelSearch) {
        auto maybeOutput = runOneBlastSearch(PROTEIN, queries, extraParameters);
        if (!maybeOutput)
            return maybeOutput.takeError();
        blastOutput += *maybeOutput;
    }

    if (m_cancelSearch)
        return searchTextError("BLAST search", "BLAST search cancelled");

    // If the code got here, then the search completed successfully.
    auto [nodeHits, pathHits] =
            buildHitsFromBlastTabular(blastOutput, queries, TabularSubjectMode::Nucleotide);
    queries.addNodeHits(nodeHits);
    queries.findQueryPaths();
    queries.addPathHits(pathHits);
    queries.searchOccurred();

    return bandage::Error::success();
}

bandage::Error BlastSearch::doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                              bool includePaths,
                                              QString extraParameters) {
    cleanUp();

    if (auto E = buildDatabase(graph, includePaths))
        return E;

    if (auto loaded = loadQueriesFromFile(queriesFilename); !loaded)
        return loaded.takeError();

    return doSearch(queries(), extraParameters);
}

bandage::Expected<int> BlastSearch::loadQueriesFromFile(QString fullFileName) {
    return loadFastaQueries(*this, fullFileName);
}

void BlastSearch::cancelDatabaseBuild() {
    // Set the flag even before m_buildDb exists so the FASTA write loop can stop.
    m_cancelBuildDatabase = true;
    if (m_buildDb)
        m_buildDb->kill();
}

void BlastSearch::cancelSearch() {
    if (!m_doSearch)
        return;

    m_cancelSearch = true;
    if (m_doSearch)
        m_doSearch->kill();
}

QString BlastSearch::annotationGroupName() const {
    return g_settings->blastAnnotationGroupName;
}
