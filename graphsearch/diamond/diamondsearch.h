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

#include "graphsearch/graphsearch.h"

#include <QDir>
#include <QString>

class QProcess;

namespace search {
class Queries;

// DIAMOND searches a protein database built from the graph.  Nucleotide queries
// are translated against it with blastx, protein queries with blastp.
class DiamondSearch : public search::GraphSearch {
    Q_OBJECT
public:
    explicit DiamondSearch(const QDir &workDir = QDir::temp(), QObject *parent = nullptr);
    virtual ~DiamondSearch() = default;

    bandage::Error doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                     bool includePaths = false,
                                     QString extraParameters = "") override;
    bandage::Expected<int> loadQueriesFromFile(QString fullFileName) override;
    bandage::Error buildDatabase(const AssemblyGraph &graph,
                                 bool includePaths = true) override;
    bandage::Error doSearch(QString extraParameters) override;
    bandage::Error doSearch(search::Queries &queries, QString extraParameters) override;

    QString name() const override { return "DIAMOND"; }
    QString queryFormat() const override { return "FASTA"; }
    QString annotationGroupName() const override { return "DIAMOND hits"; }

public slots:
    void cancelDatabaseBuild() override;
    void cancelSearch() override;

private:
    bandage::Error findTools();

    bandage::Expected<QString> runOneDiamondSearch(search::QuerySequenceType sequenceType,
                                                   const search::Queries &queries,
                                                   const QString &extraParameters);

    bool m_cancelBuildDatabase = false, m_cancelSearch = false;
    QProcess *m_buildDb = nullptr, *m_doSearch = nullptr;
    QString m_diamondCommand;
};

}
