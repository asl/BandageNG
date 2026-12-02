// Copyright 2026 BandageNG Contributors
//
// This file is part of Bandage-NG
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

#include "graph/assemblygraph.h"

#include <QAbstractTableModel>
#include <QDialog>
#include <QString>

#include <cstdint>
#include <vector>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSortFilterProxyModel;
class QSpinBox;
class QTableView;

struct QtlEntry {
    QString name;
    QString rawContig;
    QString resolvedContig;
    uint64_t peakStart = 0;
    uint64_t peakEnd = 0;
    bool isPointPeak = false;
    QString score;
};

struct QtlPathChoice {
    QString fullName;
    QString sample;
    uint32_t haplotype = 0;
    QString contig;
    uint64_t lengthBp = 0;
    uint8_t isIndexed = 1;
};

class QtlTableModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Columns : int {
        Name = 0,
        Contig = 1,
        Interval = 2,
        Window = 3,
        Score = 4,
        TotalColumns = 5
    };

    explicit QtlTableModel(QObject *parent = nullptr);

    void setEntries(std::vector<QtlEntry> entries);
    void setPaths(const std::vector<QtlPathChoice> &paths);
    void setPreferredPrefix(const QString &sample, uint32_t haplotype);
    void setWindowSizeBp(uint64_t windowBp);

    [[nodiscard]] int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    [[nodiscard]] int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    [[nodiscard]] QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

    [[nodiscard]] const QtlEntry *entryAt(int row) const;
    [[nodiscard]] QString resolveContig(const QString &rawContig) const;
    [[nodiscard]] std::pair<uint64_t, uint64_t> windowRangeForEntry(const QtlEntry &entry) const;
    [[nodiscard]] QString regionSpecAt(int row) const;

private:
    void reresolveAll();

    std::vector<QtlEntry> m_entries;
    std::vector<QtlPathChoice> m_paths;
    QString m_preferredSample;
    uint32_t m_preferredHaplotype = 0;
    uint64_t m_windowSizeBp = 100000;
};

class QtlBrowserDialog : public QDialog {
    Q_OBJECT
public:
    explicit QtlBrowserDialog(AssemblyGraph &graph, QWidget *parent = nullptr);

    void refresh();
    bool loadQtlFile(const QString &filePath, QString *errorMessage = nullptr);

    [[nodiscard]] QTableView *tableView() const { return m_tableView; }
    [[nodiscard]] QLineEdit *filterEdit() const { return m_filterEdit; }
    [[nodiscard]] QComboBox *pathCombo() const { return m_pathCombo; }
    [[nodiscard]] QDoubleSpinBox *windowKbSpinBox() const { return m_windowKbSpin; }
    [[nodiscard]] QLineEdit *startEdit() const { return m_startEdit; }
    [[nodiscard]] QLineEdit *endEdit() const { return m_endEdit; }
    [[nodiscard]] QSpinBox *contextBpSpinBox() const { return m_contextSpin; }
    [[nodiscard]] QComboBox *snarlModeCombo() const { return m_snarlCombo; }
    [[nodiscard]] QPushButton *plotButton() const { return m_plotButton; }

    [[nodiscard]] QString currentRegionSpec() const;
    [[nodiscard]] QString regionSpecAtRow(int proxyRow) const;

signals:
    void plotRegionRequested(const QString &regionSpec, int contextBp, int snarlMode);
    void gbzDbCreated(const QString &dbPath);

private slots:
    void browseQtlFile();
    void pathSelectionChanged(int index);
    void windowSizeChanged(double valueKb);
    void shiftWindowPrev();
    void shiftWindowNext();
    void emitPlotCurrentWindow();
    void plotSelectedQtl();
    void qtlSelectionChanged();
    void buildGbzDbCache();

private:
    int currentSourceRow() const;
    void applyEntryToControls(const QtlEntry &entry);
    void updateStatusLabel();

    AssemblyGraph &m_graph;
    std::vector<QtlPathChoice> m_pathChoices;
    QtlTableModel *m_model = nullptr;
    QSortFilterProxyModel *m_proxyModel = nullptr;

    QLabel *m_statusLabel = nullptr;
    QComboBox *m_pathCombo = nullptr;
    QLineEdit *m_startEdit = nullptr;
    QLineEdit *m_endEdit = nullptr;
    QDoubleSpinBox *m_windowKbSpin = nullptr;
    QSpinBox *m_contextSpin = nullptr;
    QComboBox *m_snarlCombo = nullptr;
    QPushButton *m_prevButton = nullptr;
    QPushButton *m_nextButton = nullptr;
    QPushButton *m_plotButton = nullptr;
    QPushButton *m_buildDbButton = nullptr;

    QPushButton *m_loadQtlButton = nullptr;
    QLineEdit *m_filterEdit = nullptr;
    QTableView *m_tableView = nullptr;
    QPushButton *m_plotSelectedButton = nullptr;
};
