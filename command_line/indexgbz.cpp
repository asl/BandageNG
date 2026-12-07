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

#include "indexgbz.h"

#ifdef BANDAGE_ENABLE_GBZ
#include "io/gbz_session.h"
#endif

#include <CLI/CLI.hpp>

#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QTextStream>

CLI::App *addIndexGbzSubcommand(CLI::App &app, IndexGbzCmd &cmd) {
    auto *indexGbz = app.add_subcommand(
        "index-gbz",
        "Inspect paths or build a GBZ-base SQLite cache (.gbz.db) from a .gbz file");

    indexGbz->add_option("<input>", cmd.m_input,
                         "Input .gbz file (or .gbz.db SQLite cache with --list-paths)")
        ->required()
        ->check(CLI::ExistingFile);
    indexGbz->add_option("[output]", cmd.m_output,
                         "Output .gbz.db SQLite file (default: <input>.db)");
    indexGbz->add_option("--reference-sample", cmd.m_referenceSamples,
                         "Sample name(s) to index with coordinates in SQLite (auto-detected if omitted)");
    indexGbz->add_flag("--list-paths", cmd.m_listPaths,
                       "List paths and sequence lengths in TSV format and exit");
    indexGbz->add_flag("-f,--force", cmd.m_force,
                       "Overwrite output .gbz.db if it already exists");

    indexGbz->footer("Supports both Minigraph-Cactus and PGGB .gbz graphs.");
    return indexGbz;
}

int handleIndexGbzCmd(QApplication *app,
                      const CLI::App &cli, const IndexGbzCmd &cmd) {
    Q_UNUSED(app);
    Q_UNUSED(cli);

    QTextStream out(stdout);
    QTextStream err(stderr);

#ifndef BANDAGE_ENABLE_GBZ
    Q_UNUSED(cmd);
    err << "Bandage-NG error: GBZ support is disabled in this build." << Qt::endl;
    return 1;
#else
    const QString inputPath = QString::fromStdString(cmd.m_input.generic_string());

    if (cmd.m_listPaths) {
        auto sessionRes = io::GbzSession::open(inputPath);
        if (!sessionRes) {
            err << "Bandage-NG error: " << QString::fromStdString(bandage::toString(sessionRes.takeError())) << Qt::endl;
            return 1;
        }
        auto pathsRes = (*sessionRes)->listPaths();
        if (!pathsRes) {
            err << "Bandage-NG error: " << QString::fromStdString(bandage::toString(pathsRes.takeError())) << Qt::endl;
            return 1;
        }

        out << "path\tsample\thaplotype\tcontig\tfragment\tlength_bp\tindexed\n";
        for (const auto &p : *pathsRes) {
            out << QString::fromStdString(p.displayName()) << '\t'
                << QString::fromStdString(p.sample) << '\t'
                << p.haplotype << '\t'
                << QString::fromStdString(p.contig) << '\t'
                << p.fragment << '\t'
                << p.lengthBp << '\t'
                << static_cast<unsigned>(p.isIndexed) << '\n';
        }
        out.flush();
        return 0;
    }

    QString outPath = cmd.m_output.empty()
        ? (inputPath + ".db")
        : QString::fromStdString(cmd.m_output.generic_string());

    if (QFileInfo::exists(outPath)) {
        if (!cmd.m_force) {
            err << "Bandage-NG error: output file already exists: " << outPath
                << " (pass --force to overwrite)" << Qt::endl;
            return 1;
        }
        if (!QFile::remove(outPath)) {
            err << "Bandage-NG error: could not remove existing output file: " << outPath << Qt::endl;
            return 1;
        }
    }

    std::string refSamples;
    for (size_t i = 0; i < cmd.m_referenceSamples.size(); ++i) {
        if (i > 0)
            refSamples.push_back(' ');
        refSamples += cmd.m_referenceSamples[i];
    }

    if (auto res = io::GbzSession::createDbFromGbz(inputPath, outPath, refSamples)) {
        err << "Bandage-NG error: " << QString::fromStdString(bandage::toString(std::move(res))) << Qt::endl;
        return 1;
    }

    out << outPath << '\n';
    out.flush();
    return 0;
#endif
}
