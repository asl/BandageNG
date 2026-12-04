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

#pragma once

#include "graphlayout.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include <QObject>
#include <QString>
#include <QFutureSynchronizer>

class AssemblyGraph;
class GraphLayouter;

class GraphLayoutWorker : public QObject {
    Q_OBJECT

public:
    GraphLayoutWorker(int graphLayoutQuality,
                      bool useLinearLayout,
                      double graphLayoutComponentSeparation,
                      double aspectRatio = 1.333333,
                      int layoutSeed = -1,
                      bool useFastLargeComponentLayout = true,
                      int fastLayoutComponentThreshold = 1000);
    ~GraphLayoutWorker() override;

    GraphLayout layoutGraph(const AssemblyGraph &graph);

private:
    QFutureSynchronizer<void> m_taskSynchronizer;
    std::mutex m_stateMutex;
    std::vector<std::unique_ptr<GraphLayouter>> m_state;
    std::atomic<bool> m_cancelled{false};
    int m_graphLayoutQuality;
    bool m_useLinearLayout;
    double m_graphLayoutComponentSeparation;
    double m_aspectRatio;
    int m_layoutSeed;
    bool m_useFastLargeComponentLayout;
    int m_fastLayoutComponentThreshold;

public slots:
    [[maybe_unused]] void cancelLayout();

signals:
    // Layout progress as a (value, max) pair with an arbitrary max. Layout work
    // advances value from 0 to max - 2, then "Packing components..." is reported
    // at max - 2 and "Finalizing..." at max - 1. max is constant for a run.
    // May be emitted from worker threads; connect with a queued connection (the
    // default across threads) when the receiver lives in the GUI thread.
    void progress(int value, int max, const QString &message);
};