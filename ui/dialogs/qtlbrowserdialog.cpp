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

#include "qtlbrowserdialog.h"

#include "graph/genomicregion.h"
#include "program/llvm.h"
#ifdef BANDAGE_ENABLE_GBZ
#include "io/gbz_session.h"
#endif
#include "program/globals.h"
#include "program/memory.h"
#include "program/settings.h"
#include "graph/sequenceutils.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QSpinBox>
#include <QTableView>
#include <QTextStream>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace {

QString stripChrPrefix(const QString &s) {
    if (s.startsWith("chr", Qt::CaseInsensitive))
        return s.mid(3);
    return s;
}

bool parseU64Token(const QString &token, uint64_t *out) {
    QString clean = token.trimmed();
    clean.remove(',');
    clean.remove('_');
    if (clean.isEmpty())
        return false;
    const std::string utf8 = clean.toStdString();
    uint64_t val = 0;
    auto [ptr, ec] = std::from_chars(utf8.data(), utf8.data() + utf8.size(), val);
    if (ec != std::errc{} || ptr != utf8.data() + utf8.size())
        return false;
    *out = val;
    return true;
}

bool isCoordinateText(const QString &s, uint64_t *outVal) {
    const QString trimmed = s.trimmed();
    if (trimmed.isEmpty())
        return false;
    auto res = graph::GenomicRegion::parseCoordinate(trimmed.toStdString());
    if (!res) {
        bandage::consumeError(res.takeError());
        return false;
    }
    *outVal = *res;
    return true;
}

QString formatBp(uint64_t bp) {
    return QString::number(bp);
}

} // namespace

QtlTableModel::QtlTableModel(QObject *parent)
    : QAbstractTableModel(parent) {}

void QtlTableModel::setEntries(std::vector<QtlEntry> entries) {
    beginResetModel();
    m_entries = std::move(entries);
    reresolveAll();
    endResetModel();
}

void QtlTableModel::setPaths(const std::vector<QtlPathChoice> &paths) {
    m_paths = paths;
    reresolveAll();
    if (!m_entries.empty()) {
        emit dataChanged(index(0, Contig), index(rowCount() - 1, Window));
    }
}

void QtlTableModel::setPreferredPrefix(const QString &sample, uint32_t haplotype) {
    m_preferredSample = sample;
    m_preferredHaplotype = haplotype;
    reresolveAll();
    if (!m_entries.empty()) {
        emit dataChanged(index(0, Contig), index(rowCount() - 1, Window));
    }
}

void QtlTableModel::setWindowSizeBp(uint64_t windowBp) {
    m_windowSizeBp = std::max<uint64_t>(100, windowBp);
    if (!m_entries.empty()) {
        emit dataChanged(index(0, Window), index(rowCount() - 1, Window));
    }
}

int QtlTableModel::rowCount(const QModelIndex &) const {
    return static_cast<int>(m_entries.size());
}

int QtlTableModel::columnCount(const QModelIndex &) const {
    return TotalColumns;
}

QVariant QtlTableModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount())
        return {};

    const QtlEntry &entry = m_entries[index.row()];
    const auto col = static_cast<Columns>(index.column());

    if (role == Qt::TextAlignmentRole) {
        if (col == Interval || col == Window || col == Score)
            return QVariant(Qt::AlignRight | Qt::AlignVCenter);
        return QVariant(Qt::AlignLeft | Qt::AlignVCenter);
    }

    const auto [winStart, winEnd] = windowRangeForEntry(entry);

    if (role == Qt::UserRole) {
        switch (col) {
            case Name: return entry.name;
            case Contig: return entry.resolvedContig;
            case Interval: return static_cast<qulonglong>(entry.peakStart);
            case Window: return static_cast<qulonglong>(winStart);
            case Score: {
                bool ok = false;
                double v = entry.score.toDouble(&ok);
                return ok ? QVariant(v) : QVariant(entry.score);
            }
            case TotalColumns: break;
        }
        return {};
    }

    if (role == Qt::DisplayRole) {
        switch (col) {
            case Name:
                return entry.name;
            case Contig:
                return entry.resolvedContig;
            case Interval:
                if (entry.isPointPeak)
                    return formatBp(entry.peakStart);
                return QString("%1-%2").arg(formatBp(entry.peakStart), formatBp(entry.peakEnd));
            case Window:
                return QString("%1-%2").arg(formatBp(winStart), formatBp(winEnd));
            case Score:
                return entry.score;
            case TotalColumns:
                break;
        }
    }

    return {};
}

QVariant QtlTableModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (static_cast<Columns>(section)) {
        case Name: return QString("Trait / Name");
        case Contig: return QString("Contig / Path");
        case Interval: return QString("Peak / Interval");
        case Window: return QString("Window");
        case Score: return QString("Score / P-val");
        case TotalColumns: break;
    }
    return {};
}

const QtlEntry *QtlTableModel::entryAt(int row) const {
    if (row < 0 || row >= rowCount())
        return nullptr;
    return &m_entries[row];
}

QString QtlTableModel::resolveContig(const QString &rawContig) const {
    const QString trimmed = rawContig.trimmed();
    if (trimmed.isEmpty() || trimmed.contains('#'))
        return trimmed;

    auto matchesContig = [](const QString &candidate, const QString &target) {
        if (candidate.compare(target, Qt::CaseInsensitive) == 0)
            return true;
        return stripChrPrefix(candidate).compare(stripChrPrefix(target), Qt::CaseInsensitive) == 0;
    };

    // 1. Prefer the sample/haplotype currently active in the path picker.
    if (!m_preferredSample.isEmpty()) {
        for (const auto &p : m_paths) {
            if (p.sample == m_preferredSample && p.haplotype == m_preferredHaplotype &&
                matchesContig(p.contig, trimmed)) {
                return p.fullName;
            }
        }
        for (const auto &p : m_paths) {
            if (p.sample == m_preferredSample && matchesContig(p.contig, trimmed))
                return p.fullName;
        }
    }

    // 2. Otherwise prefer explicit reference paths, then indexed hap 0, then any matching path.
    const QtlPathChoice *best = nullptr;
    int bestRank = -1;
    for (const auto &p : m_paths) {
        if (!matchesContig(p.contig, trimmed))
            continue;
        int rank = (p.isIndexed * 100) + (p.haplotype == 0 ? 10 : 0) + (p.contig == trimmed ? 1 : 0);
        if (rank > bestRank) {
            bestRank = rank;
            best = &p;
        }
    }

    return best ? best->fullName : trimmed;
}

std::pair<uint64_t, uint64_t> QtlTableModel::windowRangeForEntry(const QtlEntry &entry) const {
    if (!entry.isPointPeak && entry.peakEnd > entry.peakStart)
        return {entry.peakStart, entry.peakEnd};

    const uint64_t halfWin = std::max<uint64_t>(50, m_windowSizeBp / 2);
    const uint64_t start = entry.peakStart > halfWin ? (entry.peakStart - halfWin) : 0;
    const uint64_t end = (entry.peakStart <= std::numeric_limits<uint64_t>::max() - halfWin)
                             ? (entry.peakStart + halfWin)
                             : std::numeric_limits<uint64_t>::max();
    return {start, std::max(start + 1, end)};
}

QString QtlTableModel::regionSpecAt(int row) const {
    const QtlEntry *entry = entryAt(row);
    if (!entry)
        return {};
    const auto [start, end] = windowRangeForEntry(*entry);
    const QString contig = entry->resolvedContig.isEmpty() ? entry->rawContig : entry->resolvedContig;
    return QString("%1:%2-%3").arg(contig).arg(start).arg(end);
}

void QtlTableModel::reresolveAll() {
    for (auto &entry : m_entries)
        entry.resolvedContig = resolveContig(entry.rawContig);
}

QtlBrowserDialog::QtlBrowserDialog(AssemblyGraph &graph, QWidget *parent)
    : QDialog(parent), m_graph(graph) {
    setWindowTitle("Genomic Window & QTL Explorer");
    resize(820, 560);

    m_model = new QtlTableModel(this);
    m_proxyModel = new QSortFilterProxyModel(this);
    m_proxyModel->setSourceModel(m_model);
    m_proxyModel->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_proxyModel->setFilterKeyColumn(-1);
    m_proxyModel->setSortRole(Qt::UserRole);

    auto *mainLayout = new QVBoxLayout(this);

    m_statusLabel = new QLabel(this);
    m_statusLabel->setWordWrap(true);
    mainLayout->addWidget(m_statusLabel);

    // Genomic window controls
    auto *windowGroup = new QGroupBox("Genomic Window", this);
    auto *windowLayout = new QVBoxLayout(windowGroup);

    auto *pathRow = new QHBoxLayout();
    pathRow->addWidget(new QLabel("Path / Contig:", windowGroup));
    m_pathCombo = new QComboBox(windowGroup);
    m_pathCombo->setEditable(true);
    m_pathCombo->setInsertPolicy(QComboBox::NoInsert);
    m_pathCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    pathRow->addWidget(m_pathCombo, 1);

    m_buildDbButton = new QPushButton("Build .gbz.db Cache...", windowGroup);
    m_buildDbButton->setToolTip("Build an on-disk GBZ-base SQLite index for fast repeated QTL window slicing");
    pathRow->addWidget(m_buildDbButton);
    windowLayout->addLayout(pathRow);

    auto *coordsRow = new QHBoxLayout();
    coordsRow->addWidget(new QLabel("Start (bp):", windowGroup));
    m_startEdit = new QLineEdit("0", windowGroup);
    m_startEdit->setPlaceholderText("e.g. 85000000 or 85M");
    coordsRow->addWidget(m_startEdit);

    coordsRow->addWidget(new QLabel("End (bp):", windowGroup));
    m_endEdit = new QLineEdit("100000", windowGroup);
    m_endEdit->setPlaceholderText("e.g. 85100000 or 85.1M");
    coordsRow->addWidget(m_endEdit);

    coordsRow->addWidget(new QLabel("Window (Kb):", windowGroup));
    m_windowKbSpin = new QDoubleSpinBox(windowGroup);
    m_windowKbSpin->setRange(0.1, 100000.0);
    m_windowKbSpin->setDecimals(1);
    m_windowKbSpin->setValue(100.0);
    m_windowKbSpin->setSingleStep(25.0);
    coordsRow->addWidget(m_windowKbSpin);

    m_prevButton = new QPushButton("<< Prev", windowGroup);
    m_nextButton = new QPushButton("Next >>", windowGroup);
    coordsRow->addWidget(m_prevButton);
    coordsRow->addWidget(m_nextButton);
    windowLayout->addLayout(coordsRow);

    auto *sliceRow = new QHBoxLayout();
    sliceRow->addWidget(new QLabel("Context (bp):", windowGroup));
    m_contextSpin = new QSpinBox(windowGroup);
    m_contextSpin->setRange(0, 1000000);
    m_contextSpin->setSingleStep(500);
    m_contextSpin->setValue(g_settings ? g_settings->regionContextBp.val : 1000);
    sliceRow->addWidget(m_contextSpin);

    sliceRow->addWidget(new QLabel("Snarls:", windowGroup));
    m_snarlCombo = new QComboBox(windowGroup);
    m_snarlCombo->addItem("None", 0);
    m_snarlCombo->addItem("Contained", 1);
    m_snarlCombo->addItem("Overlapping", 2);
    if (g_settings)
        m_snarlCombo->setCurrentIndex(std::clamp(g_settings->regionSnarlMode, 0, 2));
    sliceRow->addWidget(m_snarlCombo);

    sliceRow->addStretch(1);
    m_plotButton = new QPushButton("Plot Window", windowGroup);
    m_plotButton->setDefault(true);
    sliceRow->addWidget(m_plotButton);
    windowLayout->addLayout(sliceRow);

    mainLayout->addWidget(windowGroup);

    // QTL / Peak table controls
    auto *qtlGroup = new QGroupBox("QTL / Feature Table (BED / CSV / TSV)", this);
    auto *qtlLayout = new QVBoxLayout(qtlGroup);

    auto *qtlTopRow = new QHBoxLayout();
    m_loadQtlButton = new QPushButton("Load BED/CSV/TSV...", qtlGroup);
    m_filterEdit = new QLineEdit(qtlGroup);
    m_filterEdit->setPlaceholderText("Filter QTL traits, chromosomes, scores...");
    m_filterEdit->setClearButtonEnabled(true);
    qtlTopRow->addWidget(m_loadQtlButton);
    qtlTopRow->addWidget(m_filterEdit, 1);
    qtlLayout->addLayout(qtlTopRow);

    m_tableView = new QTableView(qtlGroup);
    m_tableView->setModel(m_proxyModel);
    m_tableView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tableView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tableView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tableView->setSortingEnabled(true);
    m_tableView->horizontalHeader()->setStretchLastSection(false);
    m_tableView->horizontalHeader()->setSectionResizeMode(QtlTableModel::Name, QHeaderView::Stretch);
    m_tableView->horizontalHeader()->setSectionResizeMode(QtlTableModel::Contig, QHeaderView::Stretch);
    m_tableView->verticalHeader()->setVisible(false);
    qtlLayout->addWidget(m_tableView, 1);

    auto *qtlBottomRow = new QHBoxLayout();
    m_plotSelectedButton = new QPushButton("Plot Selected QTL", qtlGroup);
    m_plotSelectedButton->setEnabled(false);
    auto *buttonBox = new QDialogButtonBox(QDialogButtonBox::Close, this);
    qtlBottomRow->addWidget(m_plotSelectedButton);
    qtlBottomRow->addStretch(1);
    qtlBottomRow->addWidget(buttonBox);
    qtlLayout->addLayout(qtlBottomRow);

    mainLayout->addWidget(qtlGroup, 1);

    connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::close);
    connect(m_loadQtlButton, &QPushButton::clicked, this, &QtlBrowserDialog::browseQtlFile);
    connect(m_filterEdit, &QLineEdit::textChanged,
            m_proxyModel, &QSortFilterProxyModel::setFilterFixedString);
    connect(m_pathCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, &QtlBrowserDialog::pathSelectionChanged);
    connect(m_windowKbSpin, qOverload<double>(&QDoubleSpinBox::valueChanged),
            this, &QtlBrowserDialog::windowSizeChanged);
    connect(m_prevButton, &QPushButton::clicked, this, &QtlBrowserDialog::shiftWindowPrev);
    connect(m_nextButton, &QPushButton::clicked, this, &QtlBrowserDialog::shiftWindowNext);
    connect(m_plotButton, &QPushButton::clicked, this, &QtlBrowserDialog::emitPlotCurrentWindow);
    connect(m_plotSelectedButton, &QPushButton::clicked, this, &QtlBrowserDialog::plotSelectedQtl);
    connect(m_buildDbButton, &QPushButton::clicked, this, &QtlBrowserDialog::buildGbzDbCache);
    connect(m_tableView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &QtlBrowserDialog::qtlSelectionChanged);
    connect(m_tableView, &QTableView::doubleClicked,
            this, [this](const QModelIndex &) { plotSelectedQtl(); });

    refresh();
}

void QtlBrowserDialog::refresh() {
    m_pathChoices.clear();
    const QString prevText = m_pathCombo->currentText().trimmed();

    m_pathCombo->blockSignals(true);
    m_pathCombo->clear();

    bool hasGbz = false;
#ifdef BANDAGE_ENABLE_GBZ
    if (m_graph.hasGbzSession()) {
        hasGbz = true;
        auto pathsRes = m_graph.gbzSession()->listPaths();
        if (!pathsRes) {
            bandage::consumeError(pathsRes.takeError());
        } else {
            for (const auto &p : *pathsRes) {
                if (p.isIndexed == 0)
                    continue;
                QtlPathChoice choice;
                choice.fullName = QString::fromStdString(p.panSnPrefix());
                choice.sample = QString::fromStdString(p.sample);
                choice.haplotype = p.haplotype;
                choice.contig = QString::fromStdString(p.contig);
                choice.lengthBp = p.lengthBp;
                choice.isIndexed = p.isIndexed;
                m_pathChoices.push_back(choice);
            }
        }
    }
#endif

    if (!hasGbz || m_pathChoices.empty()) {
        std::unordered_set<std::string> seen;
        for (const auto &w : m_graph.m_deBruijnGraphWalks) {
            std::string prefix = w.sampleId + "#" + std::to_string(w.hapIndex) + "#" + w.seqId;
            if (!seen.insert(prefix).second)
                continue;
            QtlPathChoice choice;
            choice.fullName = QString::fromStdString(prefix);
            choice.sample = QString::fromStdString(w.sampleId);
            choice.haplotype = w.hapIndex;
            choice.contig = QString::fromStdString(w.seqId);
            choice.lengthBp = w.seqEnd;
            choice.isIndexed = 1;
            m_pathChoices.push_back(choice);
        }
        std::string key;
        for (auto it = m_graph.m_deBruijnGraphPaths.begin(); it != m_graph.m_deBruijnGraphPaths.end(); ++it) {
            it.key(key);
            if (!seen.insert(key).second)
                continue;
            QtlPathChoice choice;
            choice.fullName = QString::fromStdString(key);
            choice.contig = choice.fullName;
            choice.lengthBp = static_cast<uint64_t>(std::max<qint64>(0, it.value().getLength()));
            choice.isIndexed = 1;
            m_pathChoices.push_back(choice);
        }
    }

    // Prefer reference paths first, then sorted by name.
    std::sort(m_pathChoices.begin(), m_pathChoices.end(),
              [](const QtlPathChoice &a, const QtlPathChoice &b) {
                  if (a.isIndexed != b.isIndexed)
                      return a.isIndexed > b.isIndexed;
                  return a.fullName < b.fullName;
              });

    for (const auto &c : m_pathChoices) {
        const QString label = c.lengthBp > 0
            ? QString("%1 (%2 bp)").arg(c.fullName).arg(c.lengthBp)
            : c.fullName;
        m_pathCombo->addItem(label, c.fullName);
    }

    if (!prevText.isEmpty()) {
        int idx = m_pathCombo->findData(prevText);
        if (idx >= 0)
            m_pathCombo->setCurrentIndex(idx);
        else
            m_pathCombo->setEditText(prevText);
    } else if (m_pathCombo->count() > 0) {
        m_pathCombo->setCurrentIndex(0);
    }
    m_pathCombo->blockSignals(false);

    m_model->setPaths(m_pathChoices);
    if (m_pathCombo->currentIndex() >= 0 && m_pathCombo->currentIndex() < static_cast<int>(m_pathChoices.size())) {
        const auto &sel = m_pathChoices[m_pathCombo->currentIndex()];
        m_model->setPreferredPrefix(sel.sample, sel.haplotype);
    }

    updateStatusLabel();
}

void QtlBrowserDialog::updateStatusLabel() {
#ifdef BANDAGE_ENABLE_GBZ
    if (m_graph.hasGbzSession()) {
        const auto session = m_graph.gbzSession();
        const bool isDb = session->isSqliteDb();
        m_buildDbButton->setEnabled(!isDb);
        m_statusLabel->setText(
            QString("GBZ session (%1): %2 total nodes, %3 paths indexed. Select a path & interval or load a QTL BED/CSV/TSV table to plot.")
                .arg(isDb ? "SQLite .gbz.db" : "in-memory .gbz")
                .arg(session->totalNodes())
                .arg(m_pathChoices.size()));
        return;
    }
#endif
    m_buildDbButton->setEnabled(false);
    m_statusLabel->setText(
        QString("In-memory graph mode: %1 paths/walks available for region scoping.")
            .arg(m_pathChoices.size()));
}

bool QtlBrowserDialog::loadQtlFile(const QString &filePath, QString *errorMessage) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errorMessage)
            *errorMessage = QString("Could not open QTL file: %1").arg(filePath);
        return false;
    }

    const QString lowerName = QFileInfo(filePath).fileName().toLower();
    const bool isBed = lowerName.endsWith(".bed") || lowerName.endsWith(".bed.txt");

    QTextStream in(&file);
    std::vector<QtlEntry> entries;
    bool headerParsed = false;
    bool usesTabs = lowerName.endsWith(".tsv") || isBed;

    int nameCol = -1;
    int chrCol = 0;
    int posCol = -1;
    int startCol = 1;
    int endCol = -1;
    int scoreCol = -1;

    int rowNum = 0;
    while (!in.atEnd()) {
        const QString rawLine = in.readLine().trimmed();
        if (rawLine.isEmpty() || rawLine.startsWith('#'))
            continue;
        if (isBed && (rawLine.startsWith("track ") || rawLine.startsWith("browser ")))
            continue;

        if (!headerParsed && !isBed && rawLine.contains('\t'))
            usesTabs = true;

        QStringList cols;
        if (usesTabs) {
            cols = rawLine.split('\t');
        } else if (isBed) {
            cols = rawLine.simplified().split(' ');
        } else {
            cols = utils::splitCsv(rawLine, ",");
        }
        for (QString &c : cols)
            c = c.trimmed();

        if (cols.size() < 2)
            continue;

        if (isBed) {
            if (cols.size() < 3)
                continue;
            uint64_t s = 0;
            uint64_t e = 0;
            if (!parseU64Token(cols[1], &s) || !parseU64Token(cols[2], &e))
                continue;
            if (e < s)
                std::swap(s, e);
            QtlEntry entry;
            entry.rawContig = cols[0];
            entry.peakStart = s;
            entry.peakEnd = e;
            entry.isPointPeak = (e <= s + 1);
            entry.name = (cols.size() >= 4 && !cols[3].isEmpty())
                             ? cols[3]
                             : QString("QTL_%1").arg(++rowNum);
            if (cols.size() >= 5)
                entry.score = cols[4];
            entries.push_back(std::move(entry));
            continue;
        }

        // Detect header row once at start of non-BED table.
        if (!headerParsed) {
            headerParsed = true;
            uint64_t dummy = 0;
            const bool col1Numeric = cols.size() > 1 && isCoordinateText(cols[1], &dummy);
            const bool col2Numeric = cols.size() > 2 && isCoordinateText(cols[2], &dummy);
            if (!col1Numeric && !col2Numeric) {
                nameCol = -1;
                chrCol = -1;
                posCol = -1;
                startCol = -1;
                endCol = -1;
                scoreCol = -1;
                for (int i = 0; i < cols.size(); ++i) {
                    const QString h = cols[i].toLower();
                    if (nameCol < 0 && (h.contains("trait") || h.contains("name") || h == "qtl" || h == "id" || h == "marker"))
                        nameCol = i;
                    else if (chrCol < 0 && (h == "chr" || h == "chrom" || h == "chromosome" || h.contains("contig") || h == "path" || h == "seq"))
                        chrCol = i;
                    else if (startCol < 0 && (h == "start" || h == "bp_start" || h == "begin"))
                        startCol = i;
                    else if (endCol < 0 && (h == "end" || h == "stop" || h == "bp_end"))
                        endCol = i;
                    else if (posCol < 0 && (h == "pos" || h == "position" || h == "peak" || h == "bp" || h == "snp_pos"))
                        posCol = i;
                    else if (scoreCol < 0 && (h.contains("lod") || h.contains("pval") || h.contains("p_val") || h == "p" || h.contains("score") || h.contains("log10")))
                        scoreCol = i;
                }
                if (chrCol < 0)
                    chrCol = 0;
                continue;
            }

            // Headerless CSV/TSV layout heuristic:
            if (col1Numeric) {
                chrCol = 0;
                if (col2Numeric) {
                    startCol = 1;
                    endCol = 2;
                    nameCol = cols.size() > 3 ? 3 : -1;
                    scoreCol = cols.size() > 4 ? 4 : -1;
                } else {
                    posCol = 1;
                    nameCol = cols.size() > 2 ? 2 : -1;
                    scoreCol = cols.size() > 3 ? 3 : -1;
                }
            } else if (col2Numeric) {
                nameCol = 0;
                chrCol = 1;
                uint64_t dummyEnd = 0;
                if (cols.size() > 3 && isCoordinateText(cols[3], &dummyEnd)) {
                    startCol = 2;
                    endCol = 3;
                    scoreCol = cols.size() > 4 ? 4 : -1;
                } else {
                    posCol = 2;
                    scoreCol = cols.size() > 3 ? 3 : -1;
                }
            }
        }

        if (chrCol < 0 || chrCol >= cols.size())
            continue;

        QtlEntry entry;
        entry.rawContig = cols[chrCol];
        if (nameCol >= 0 && nameCol < cols.size() && !cols[nameCol].isEmpty())
            entry.name = cols[nameCol];
        else
            entry.name = QString("QTL_%1").arg(++rowNum);

        if (scoreCol >= 0 && scoreCol < cols.size())
            entry.score = cols[scoreCol];

        uint64_t s = 0;
        uint64_t e = 0;
        if (startCol >= 0 && startCol < cols.size() && endCol >= 0 && endCol < cols.size() &&
            isCoordinateText(cols[startCol], &s) && isCoordinateText(cols[endCol], &e)) {
            if (e < s)
                std::swap(s, e);
            entry.peakStart = s;
            entry.peakEnd = e;
            entry.isPointPeak = (e <= s + 1);
        } else {
            const int pCol = posCol >= 0 ? posCol : startCol;
            if (pCol < 0 || pCol >= cols.size() || !isCoordinateText(cols[pCol], &s))
                continue;
            entry.peakStart = s;
            entry.peakEnd = s + 1;
            entry.isPointPeak = true;
        }
        entries.push_back(std::move(entry));
    }

    if (entries.empty()) {
        if (errorMessage)
            *errorMessage = QString("No valid QTL rows found in %1").arg(filePath);
        return false;
    }

    m_model->setEntries(std::move(entries));
    if (m_proxyModel->rowCount() > 0)
        m_tableView->selectRow(0);
    qtlSelectionChanged();
    return true;
}

void QtlBrowserDialog::browseQtlFile() {
    const QString path = QFileDialog::getOpenFileName(
        this,
        "Load QTL / Genomic Intervals",
        g_memory ? g_memory->rememberedPath : QString(),
        "QTL Tables (*.bed *.csv *.tsv *.txt);;All files (*)");
    if (path.isEmpty())
        return;

    QString err;
    if (!loadQtlFile(path, &err)) {
        QMessageBox::warning(this, "Error loading QTL table", err);
        return;
    }
    if (g_memory)
        g_memory->rememberedPath = QFileInfo(path).absolutePath();
}

void QtlBrowserDialog::pathSelectionChanged(int index) {
    if (index >= 0 && index < static_cast<int>(m_pathChoices.size())) {
        const auto &sel = m_pathChoices[index];
        m_model->setPreferredPrefix(sel.sample, sel.haplotype);
    }
}

void QtlBrowserDialog::windowSizeChanged(double valueKb) {
    m_model->setWindowSizeBp(static_cast<uint64_t>(std::llround(valueKb * 1000.0)));
}

void QtlBrowserDialog::shiftWindowPrev() {
    uint64_t start = 0;
    uint64_t end = 100000;
    isCoordinateText(m_startEdit->text(), &start);
    isCoordinateText(m_endEdit->text(), &end);
    if (end <= start)
        end = start + static_cast<uint64_t>(std::llround(m_windowKbSpin->value() * 1000.0));

    const uint64_t span = end - start;
    const uint64_t step = std::max<uint64_t>(1, span / 2);
    const uint64_t newStart = start > step ? (start - step) : 0;
    const uint64_t newEnd = newStart + span;
    m_startEdit->setText(QString::number(newStart));
    m_endEdit->setText(QString::number(newEnd));
    emitPlotCurrentWindow();
}

void QtlBrowserDialog::shiftWindowNext() {
    uint64_t start = 0;
    uint64_t end = 100000;
    isCoordinateText(m_startEdit->text(), &start);
    isCoordinateText(m_endEdit->text(), &end);
    if (end <= start)
        end = start + static_cast<uint64_t>(std::llround(m_windowKbSpin->value() * 1000.0));

    const uint64_t span = end - start;
    const uint64_t step = std::max<uint64_t>(1, span / 2);
    const uint64_t newStart = start + step;
    const uint64_t newEnd = newStart + span;
    m_startEdit->setText(QString::number(newStart));
    m_endEdit->setText(QString::number(newEnd));
    emitPlotCurrentWindow();
}

QString QtlBrowserDialog::currentRegionSpec() const {
    QString pathPart;
    const int idx = m_pathCombo->currentIndex();
    if (idx >= 0 && idx < m_pathCombo->count() && m_pathCombo->currentText() == m_pathCombo->itemText(idx)) {
        pathPart = m_pathCombo->itemData(idx).toString();
    } else {
        pathPart = m_pathCombo->currentText().trimmed();
        const int paren = pathPart.indexOf(" (");
        if (paren > 0)
            pathPart = pathPart.left(paren).trimmed();
    }

    uint64_t s = 0;
    uint64_t e = static_cast<uint64_t>(std::llround(m_windowKbSpin->value() * 1000.0));
    isCoordinateText(m_startEdit->text(), &s);
    isCoordinateText(m_endEdit->text(), &e);
    if (e < s)
        std::swap(s, e);
    return QString("%1:%2-%3").arg(pathPart).arg(s).arg(e);
}

QString QtlBrowserDialog::regionSpecAtRow(int proxyRow) const {
    if (proxyRow < 0 || proxyRow >= m_proxyModel->rowCount())
        return {};
    const QModelIndex srcIdx = m_proxyModel->mapToSource(m_proxyModel->index(proxyRow, 0));
    return m_model->regionSpecAt(srcIdx.row());
}

void QtlBrowserDialog::emitPlotCurrentWindow() {
    const QString spec = currentRegionSpec();
    if (spec.isEmpty())
        return;
    emit plotRegionRequested(spec, m_contextSpin->value(), m_snarlCombo->currentData().toInt());
}

int QtlBrowserDialog::currentSourceRow() const {
    const QModelIndexList rows = m_tableView->selectionModel()->selectedRows();
    if (rows.isEmpty())
        return -1;
    return m_proxyModel->mapToSource(rows.front()).row();
}

void QtlBrowserDialog::applyEntryToControls(const QtlEntry &entry) {
    const QString targetPath = entry.resolvedContig.isEmpty() ? entry.rawContig : entry.resolvedContig;
    const int idx = m_pathCombo->findData(targetPath);
    m_pathCombo->blockSignals(true);
    if (idx >= 0)
        m_pathCombo->setCurrentIndex(idx);
    else
        m_pathCombo->setEditText(targetPath);
    m_pathCombo->blockSignals(false);

    const auto [winStart, winEnd] = m_model->windowRangeForEntry(entry);
    m_startEdit->setText(QString::number(winStart));
    m_endEdit->setText(QString::number(winEnd));
}

void QtlBrowserDialog::plotSelectedQtl() {
    const int srcRow = currentSourceRow();
    const QtlEntry *entry = m_model->entryAt(srcRow);
    if (!entry)
        return;
    applyEntryToControls(*entry);
    emitPlotCurrentWindow();
}

void QtlBrowserDialog::qtlSelectionChanged() {
    const int srcRow = currentSourceRow();
    const QtlEntry *entry = m_model->entryAt(srcRow);
    m_plotSelectedButton->setEnabled(entry != nullptr);
    if (entry)
        applyEntryToControls(*entry);
}

void QtlBrowserDialog::buildGbzDbCache() {
#ifdef BANDAGE_ENABLE_GBZ
    if (!m_graph.hasGbzSession() || m_graph.gbzSession()->isSqliteDb())
        return;

    const QString gbzPath = m_graph.gbzSession()->fileName();
    const QString outPath = QFileDialog::getSaveFileName(
        this,
        "Save GBZ-base SQLite Index",
        gbzPath + ".db",
        "GBZ-base SQLite (*.gbz.db *.gbz-base *.db)");
    if (outPath.isEmpty())
        return;

    if (QFileInfo::exists(outPath))
        QFile::remove(outPath);

    m_buildDbButton->setEnabled(false);
    m_statusLabel->setText("Building .gbz.db SQLite cache (this may take a moment for large graphs)...");

    auto *watcher = new QFutureWatcher<bandage::Error>(this);
    connect(watcher, &QFutureWatcher<bandage::Error>::finished,
            this, [this, watcher, outPath]() {
                auto res = watcher->future().takeResult();
                watcher->deleteLater();
                if (res) {
                    updateStatusLabel();
                    QMessageBox::warning(this, "Error building .gbz.db cache",
                                         QString::fromStdString(bandage::toString(std::move(res))));
                    return;
                }
                if (auto openRes = io::GbzSession::open(outPath))
                    m_graph.setGbzSession(*openRes);
                else
                    bandage::consumeError(openRes.takeError());
                refresh();
                emit gbzDbCreated(outPath);
            });

    watcher->setFuture(QtConcurrent::run([gbzPath, outPath]() {
        return io::GbzSession::createDbFromGbz(gbzPath, outPath);
    }));
#endif
}
