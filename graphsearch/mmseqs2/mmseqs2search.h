// Copyright 2026 Anton Korobeynikov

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

#pragma once

#include "graphsearch/graphsearch.h"

#include <QDir>
#include <QString>

class QProcess;

namespace search {
class Queries;

// MMseqs2 searches a protein database built from the graph.  Nucleotide queries
// are translated against it with --search-type 2, protein queries with
// --search-type 1.
class Mmseqs2Search : public search::GraphSearch {
    Q_OBJECT
public:
    explicit Mmseqs2Search(const QDir &workDir = QDir::temp(), QObject *parent = nullptr);
    virtual ~Mmseqs2Search() = default;

    bandage::Error doAutoGraphSearch(const AssemblyGraph &graph, QString queriesFilename,
                                     bool includePaths = false,
                                     QString extraParameters = "") override;
    bandage::Expected<int> loadQueriesFromFile(QString fullFileName) override;
    bandage::Error buildDatabase(const AssemblyGraph &graph,
                                 bool includePaths = true) override;
    bandage::Error doSearch(QString extraParameters) override;
    bandage::Error doSearch(search::Queries &queries, QString extraParameters) override;

    QString name() const override { return "MMseqs2"; }
    QString queryFormat() const override { return "FASTA"; }
    QString annotationGroupName() const override { return "MMseqs2 hits"; }

public slots:
    void cancelDatabaseBuild() override;
    void cancelSearch() override;

private:
    bandage::Error findTools();

    bandage::Expected<QString> runOneMmseqs2Search(search::QuerySequenceType sequenceType,
                                                   const search::Queries &queries,
                                                   const QString &extraParameters);

    bool m_cancelBuildDatabase = false, m_cancelSearch = false;
    QProcess *m_buildDb = nullptr, *m_doSearch = nullptr;
    QString m_mmseqs2Command;
};

}
