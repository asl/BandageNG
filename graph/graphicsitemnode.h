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

#include "debruijnnode.h"
#include "small_vector/small_pod_vector.hpp"

#include <QPointF>
#include <QColor>
#include <QFont>
#include <QString>
#include <QPainterPath>
#include <QStringList>
#include <QGraphicsItem>
#include <QGraphicsSceneMouseEvent>

#include <vector>

class DeBruijnNode;
class Path;

class GraphicsItemNode : public QGraphicsItem
{
public:
    GraphicsItemNode(OrientedNode deBruijnNode,
                     GraphicsItemNode *toCopy,
                     QGraphicsItem *parent = nullptr);
    GraphicsItemNode(OrientedNode deBruijnNode,
                     double depthRelativeToMeanDrawnDepth,
                     const std::vector<QPointF> &linePoints,
                     QGraphicsItem *parent = nullptr);
    GraphicsItemNode(OrientedNode deBruijnNode,
                     double depthRelativeToMeanDrawnDepth,
                     const adt::SmallPODVector<QPointF> &linePoints,
                     QGraphicsItem *parent = nullptr);

    OrientedNode m_deBruijnNode;
    adt::SmallPODVector<QPointF> m_linePoints;
    QColor m_colour;
    QPainterPath m_path;
    float m_width;
    size_t m_grabIndex : 31;
    bool m_hasArrow : 1;

    static QSize getNodeTextSize(const QString& text);
    static float getNodeWidth(double depthRelativeToMeanDrawnDepth,
                              double depthPower,
                              double depthEffectOnWidth,
                              double averageNodeWidth);
    static void drawTextPathAtLocation(QPainter *painter, const QPainterPath& textPath, QPointF centre);
    static void drawTextAtLocation(QPainter *painter, const QStringList &lines, QPointF centre);
    static void drawTextAtLocations(QPainter *painter, const QStringList &lines, const std::vector<QPointF> &centres);

    void mousePressEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseMoveEvent(QGraphicsSceneMouseEvent *event) override;
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *, QWidget *) override;
    QPainterPath shape() const override;
    void shiftPoints(QPointF difference);
    void remakePath();
    bool usePositiveNodeColour() const;

    QPointF getFirst() const {return m_linePoints.front();}
    QPointF getSecond() const {return m_linePoints[1];}
    QPointF getLast() const {return m_linePoints.back();}
    QPointF getSecondLast() const {return m_linePoints[m_linePoints.size()-2];}
    QLineF getFirstSegment() const {
        return { m_linePoints[0], m_linePoints[1] };
    }
    QLineF getMedianSegment() const;
    QLineF getLastSegment() const {
        size_t sz = m_linePoints.size();
        return { m_linePoints[sz-2], m_linePoints[sz-1] };
    }

    std::vector<QPointF> getCentres() const;
    void setNodeColour(QColor color) { m_colour = color; }
    QStringList getNodeText() const;
    void setWidth(double depthRelativeToMeanDrawnDepth,
                  double averageNodeWidth = 5.0,
                  double depthPower = 0.5, double depthEffectOnWidth = 0.5);
    QPainterPath makePartialPath(double startFraction, double endFraction);
    double getNodePathLength();
    QPointF findLocationOnPath(double fraction);
    QRectF boundingRect() const override;
    void shiftPointsLeft();
    void shiftPointsRight();
    void fixEdgePaths(std::vector<GraphicsItemNode *> * nodes = nullptr) const;
    double posToFraction(int64_t pos) const;

private:
    void exactPathHighlightNode(QPainter *painter);
    void queryPathHighlightNode(QPainter *painter);
    void pathHighlightNode2(QPainter *painter, OrientedNode node, bool reverse, Path *path);
    QPainterPath buildPartialHighlightPath(double startFraction, double endFraction, bool reverse);
    void shiftPointSideways(bool left);
};
