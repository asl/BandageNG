// Copyright 2022 Anton Korobeynikov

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

#include "io.h"
#include "path.h"

#include "graph/assemblygraph.h"
#include "graph/debruijnedge.h"
#include "graph/debruijnnode.h"

#include "io/gfa.h"
#include "io/fileutils.h"
#include "graph/graphscope.h"
#include "program/settings.h"
#ifdef BANDAGE_ENABLE_GBZ
#include "graph/genomicregion.h"
#include "io/gbz_session.h"
#endif

#include "seq/sequence.hpp"

#include <QFileInfo>
#include <QFile>
#include <QDir>
#include <QString>
#include <QRegularExpression>
#include <memory>

#include <kseq/kseq.h>
#include <type_traits>
#include <algorithm>
#include <unordered_set>
#include <zlib.h>
#include <zstd.h>

#if defined(_MSC_VER)
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#endif

static bool checkFirstLineOfFile(const QString& fullFileName, const QString& regExp) {
    QFile inputFile(fullFileName);
    if (inputFile.open(QIODevice::ReadOnly)) {
        QTextStream in(&inputFile);
        if (in.atEnd())
            return false;

        QRegularExpression rx(regExp);
        QString line = in.readLine();
        if (rx.match(line).hasMatch())
            return true;
    }
    return false;
}

//Cursory look to see if file appears to be a FASTG file.
static bool checkFileIsFastG(const QString& fullFileName) {
    return checkFirstLineOfFile(fullFileName, "^>(NODE|EDGE).*;");
}

//Cursory look to see if file appears to be a FASTA file.
static bool checkFileIsFasta(const QString& fullFileName) {
    return checkFirstLineOfFile(fullFileName, "^>");
}

//Cursory look to see if file appears to be a GFA file.
static bool checkFileIsGfa(const QString& fullFileName) {
    QFileInfo gfaFileInfo(fullFileName);
    if (gfaFileInfo.isFile()) {
        return fullFileName.endsWith(".gfa") ||
               fullFileName.endsWith(".gfa.gz");
    }

    return false;
}

// Cursory look to see if file might be Logan assembly
static bool checkFileIsLoganCompressed(const QString& fullFileName) {
    QFileInfo gfaFileInfo(fullFileName);
    if (gfaFileInfo.isFile())
        return fullFileName.endsWith(".unitigs.fa.zst") ||
               fullFileName.endsWith(".contigs.fa.zst");

    return false;
}

static bool checkFileIsLogan(const QString& fullFileName) {
    QFileInfo gfaFileInfo(fullFileName);
    if (gfaFileInfo.isFile())
        return fullFileName.endsWith(".unitigs.fa.gz") ||
               fullFileName.endsWith(".contigs.fa.gz") ||
               fullFileName.endsWith(".unitigs.fa") ||
               fullFileName.endsWith(".contigs.fa");

    return false;
}

//Cursory look to see if file appears to be a Trinity.fasta file.
static bool checkFileIsTrinityFasta(const QString& fullFileName) {
    return checkFirstLineOfFile(fullFileName, "path=\\[");
}

//Cursory look to see if file appears to be an ASQG file.
static bool checkFileIsAsqg(const QString& fullFileName) {
    return checkFirstLineOfFile(fullFileName, "^HT\t");
}

static ssize_t gzgetdelim(char **buf, size_t *bufsiz, int delimiter, gzFile fp) {
    char *ptr, *eptr;

    if (*buf == NULL || *bufsiz == 0) {
        *bufsiz = BUFSIZ;
        if ((*buf = (char *)malloc(*bufsiz)) == NULL)
            return -1;
    }

    for (ptr = *buf, eptr = *buf + *bufsiz;;) {
        signed char c = gzgetc(fp);
        if (c == -1) {
            if (gzeof(fp)) {
                ssize_t diff = (ssize_t) (ptr - *buf);
                if (diff != 0) {
                    *ptr = '\0';
                    return diff;
                }
            }
            return -1;
        }
        *ptr++ = c;
        if (c == delimiter) {
            *ptr = '\0';
            return ptr - *buf;
        }
        if (ptr + 2 >= eptr) {
            char *nbuf;
            size_t nbufsiz = *bufsiz * 2;
            ssize_t d = ptr - *buf;
            if ((nbuf = (char *)realloc(*buf, nbufsiz)) == NULL)
                return -1;

            *buf = nbuf;
            *bufsiz = nbufsiz;
            eptr = nbuf + nbufsiz;
            ptr = nbuf + d;
        }
    }
}

static ssize_t gzgetline(char **buf, size_t *bufsiz, gzFile fp) {
    ssize_t read = gzgetdelim(buf, bufsiz, '\n', fp);
    // Very big hammer to handle CRLF line endings: if the last symbol of a line
    // is CR, then replace it with 0
    if (read >= 2) {
        char *last = *buf + read - 2;
        if (*last == '\r') {
            *last = '\0';
            read -= 1;
        }
    }

    return read;
}

static Sequence storedPositiveSequence(std::string_view signedName, const Sequence &sequence) {
    SignedNodeName strand = splitSignedNodeName(signedName);
    if (!strand.positive && !sequence.empty() && !sequence.missing())
        return sequence.GetReverseComplement();
    return sequence;
}

static void assignSequence(AssemblyGraph &graph, DeBruijnNode *node, const Sequence &sequence) {
    if (DeBruijnNode::sequenceIsSelfComplement(sequence) && !node->isSelfComplement())
        graph.rekeySelfComplementRecords(node);
    node->setSequence(sequence);
    graph.collapseSelfComplementEdges(node);
}

static void insertSegmentKeys(AssemblyGraph &graph, DeBruijnNode *node) {
    const std::string base(node->getNameWithoutSign());
    graph.m_deBruijnGraphNodes[base + "+"] = node;
    graph.m_deBruijnGraphNodes[base + "-"] = node;
}

static DeBruijnNode *createStrandNode(std::string_view signedName, double depth,
                                      const Sequence &sequence, unsigned length = 0) {
    SignedNodeName strand = splitSignedNodeName(signedName);
    return new DeBruijnNode(strand.base, float(depth),
                            storedPositiveSequence(signedName, sequence), length);
}

static DeBruijnNode *createStrandNode(const QString &signedName, double depth,
                                      const Sequence &sequence, unsigned length = 0) {
    const QByteArray bytes = signedName.toLatin1();
    return createStrandNode(std::string_view(bytes.constData(), size_t(bytes.size())),
                            depth, sequence, length);
}

static std::string getOppositeNodeName(std::string_view nodeName) {
    std::string oppositeNodeName(nodeName);
    oppositeNodeName.back() = oppositeNodeName.back() == '-' ? '+' : '-';
    return oppositeNodeName;
}

//This function will look to see if there is a FASTA file (.fa or .fasta) with
//the same base name as the graph. If so, it will load it and give its
//sequences to the graph nodes with matching names. This is useful for GFA
//files which have no sequences (just '*') like ABySS makes.
//Returns true if any sequences were loaded (doesn't have to be all sequences
//in the graph).
static bool attemptToLoadSequencesFromFasta(AssemblyGraph &graph) {
    if (graph.m_sequencesLoadedFromFasta == NOT_READY ||
        graph.m_sequencesLoadedFromFasta == TRIED)
        return false;

    graph.m_sequencesLoadedFromFasta = TRIED;

    QFileInfo gfaFileInfo(graph.m_filename);
    QString baseName = gfaFileInfo.completeBaseName();
    QString fastaName = gfaFileInfo.dir().filePath(baseName + ".fa");
    QFileInfo fastaFileInfo(fastaName);
    if (!fastaFileInfo.exists()) {
        fastaName = gfaFileInfo.dir().filePath(baseName + ".fasta");
        fastaFileInfo = QFileInfo(fastaName);
    }
    if (!fastaFileInfo.exists()) {
        fastaName = gfaFileInfo.dir().filePath(baseName + ".contigs.fasta");
        fastaFileInfo = QFileInfo(fastaName);
    }
    if (!fastaFileInfo.exists())
        return false;

    bool atLeastOneNodeSequenceLoaded = false;
    std::vector<QString> names;
    std::vector<QByteArray> sequences;
    utils::readFastaFile(fastaName, names, sequences);

    for (size_t i = 0; i < names.size(); ++i) {
        QString name = names[i];
        name = name.split(QRegularExpression("\\s+"))[0];
        QString nodeName = name + "+";
        auto nodeIt = graph.m_deBruijnGraphNodes.find(nodeName.toStdString());
        if (nodeIt != graph.m_deBruijnGraphNodes.end()) {
            DeBruijnNode *posNode = *nodeIt;
            if (posNode->sequenceIsMissing()) {
                Sequence sequence{sequences[i]};
                atLeastOneNodeSequenceLoaded = true;
                assignSequence(graph, posNode, sequence);
            }
        }
    }

    return atLeastOneNodeSequenceLoaded;
}

static constexpr unsigned makeGFATag(const char name[2]) {
    return (unsigned) name[0] << 8 | name[1];
}

static bool isStandardGFATag(const char name[2]) {
    switch (makeGFATag(name)) {
        case makeGFATag("dp"):
        case makeGFATag("DP"):
        case makeGFATag("LN"):
        case makeGFATag("KC"):
        case makeGFATag("FC"):
        case makeGFATag("RC"):
        case makeGFATag("ka"):
        case makeGFATag("rd"):
        case makeGFATag("LB"):
        case makeGFATag("L2"):
        case makeGFATag("CL"):
        case makeGFATag("C2"):
            return true;
    }

    return false;
}


template<class Container, class Key>
static void maybeAddGFATags(Key k, Container &c,
                            const std::vector<gfa::tag> &tags,
                            bool ignoreStandard = true) {
    bool tagsInserted = false;
    for (const auto &tag: tags) {
        if (ignoreStandard && isStandardGFATag(tag.name))
            continue;
        c[k].push_back(tag);
        tagsInserted = true;
    }

    if (tagsInserted)
        c[k].shrink_to_fit();
}

template<class Entity>
static bool maybeAddCustomColor(Entity e,
                                const std::vector<gfa::tag> &tags,
                                const char *tag,
                                AssemblyGraph &graph) {
    if (auto cb = gfa::getTag<std::string>(tag, tags)) {
        graph.setCustomColour(e, cb->c_str());
        return true;
    }

    return false;
}

namespace io {
    // Apply the standard tags of one GFA L or J record to the stored link.
    //
    // `edge` is the one object for the link. `reversed` is set when the
    // record names the opposite direction from the stored ends. CL colours
    // the direction the record names, and C2 colours the other one. An
    // own-reverse-complement edge has one direction, so C2 is ignored.
    //
    // `fillEmptyColoursOnly` is for a record that found an existing link.
    // A colour is written only when that direction has none yet. Width,
    // pen style, and the stored tag list stay as the first record set
    // them. Otherwise WD sets the width, PS sets the pen style, and every
    // tag on the record is stored on the edge.
    //
    // Returns true when a colour was written.
    bool handleStandardGFAEdgeTags(const DeBruijnEdge *edge,
                                   bool reversed,
                                   const std::vector<gfa::tag> &tags,
                                   AssemblyGraph &graph,
                                   bool fillEmptyColoursOnly) {
        auto addColour = [&](const char *tagName, bool reverse) {
            if (auto cb = gfa::getTag<std::string>(tagName, tags)) {
                if (fillEmptyColoursOnly && graph.hasCustomColour(edge, reverse))
                    return false;
                graph.setCustomColour(edge, cb->c_str(), reverse);
                return true;
            }
            return false;
        };

        bool hasCustomColours = false;
        hasCustomColours |= addColour("CL", reversed);
        if (!edge->isOwnReverseComplement())
            hasCustomColours |= addColour("C2", !reversed);

        if (fillEmptyColoursOnly)
            return hasCustomColours;

        if (auto wd = gfa::getNumericTag("WD", tags))
            graph.setCustomStyle(edge, *wd);

        if (auto ps = gfa::getTag<int64_t>("PS", tags))
            graph.setCustomStyle(edge, Qt::PenStyle(*ps));

        maybeAddGFATags(edge, graph.m_edgeTags, tags, false);

        return hasCustomColours;
    }

    std::pair<bool, bool> handleStandardGFANodeTags(OrientedNode node,
                                                    OrientedNode reverseNode,
                                                    const std::vector<gfa::tag> &tags,
                                                    AssemblyGraph &graph) {
        bool hasCustomColours = false, hasCustomLabels = false;
        hasCustomColours |= maybeAddCustomColor(node, tags, "CL", graph);
        if (node && !node.isSelfComplement())
            hasCustomColours |= maybeAddCustomColor(reverseNode, tags, "C2", graph);

        auto lb = gfa::getTag<std::string>("LB", tags);
        auto l2 = gfa::getTag<std::string>("L2", tags);
        hasCustomLabels = lb || l2;
        if (lb) graph.setCustomLabel(node, lb->c_str());
        if (l2 && node && !node.isSelfComplement())
            graph.setCustomLabel(reverseNode, l2->c_str());

        maybeAddGFATags(node.node(), graph.m_nodeTags, tags);

        return { hasCustomColours, hasCustomLabels };
    }

    static DeBruijnNode *maybeAddSegment(std::string_view nodeName,
                                         double nodeDepth, Sequence sequence,
                                         AssemblyGraph &graph) {
        auto nodeStorage = graph.m_deBruijnGraphNodes.find(nodeName);
        // If node already exists it should be a placeholder of zero length
        if (nodeStorage != graph.m_deBruijnGraphNodes.end()) {
            DeBruijnNode *placeholder = nodeStorage.value();
            if (!placeholder->getSequence().empty())
                return nullptr;

            placeholder->setDepth(nodeDepth);
            assignSequence(graph, placeholder, storedPositiveSequence(nodeName, sequence));
            return placeholder;
        }

        auto *added = createStrandNode(nodeName, nodeDepth, sequence);
        insertSegmentKeys(graph, added);
        return added;
    }

    static bandage::Expected<DeBruijnNode *>
    addSegmentPair(std::string_view nodeName,
            double nodeDepth, Sequence sequence,
            AssemblyGraph &graph) {
        std::string oppositeNodeName = getOppositeNodeName(nodeName);

        auto *nodePtr = maybeAddSegment(nodeName, nodeDepth, sequence, graph);
        if (!nodePtr)
            return bandage::createStringError("Duplicate segment named: " + std::string(nodeName));

        // A link can create the opposite name before this segment arrives.
        // Both keys normally already point at nodePtr. A distinct placeholder
        // is folded in and then deleted.
        auto oppositeIt = graph.m_deBruijnGraphNodes.find(oppositeNodeName);
        if (oppositeIt != graph.m_deBruijnGraphNodes.end() && oppositeIt.value() != nodePtr) {
            DeBruijnNode *opposite = oppositeIt.value();
            std::vector<DeBruijnEdge *> moved(opposite->edgeBegin(), opposite->edgeEnd());
            for (DeBruijnEdge *edge : moved) {
                if (edge->getEndingNode().node() == opposite)
                    edge->setEndingNode(OrientedNode(nodePtr, edge->getEndingNode().negative()));
                if (edge->getStartingNode().node() == opposite)
                    edge->setStartingNode(OrientedNode(nodePtr, edge->getStartingNode().negative()));
                opposite->removeEdge(edge);
                nodePtr->addEdge(edge);
            }
            graph.m_deBruijnGraphNodes[oppositeNodeName] = nodePtr;
            delete opposite;
        } else if (oppositeIt == graph.m_deBruijnGraphNodes.end()) {
            graph.m_deBruijnGraphNodes[oppositeNodeName] = nodePtr;
        }

        return nodePtr;
    }

    // Add placeholder
    static auto
    addSegmentPair(const std::string &nodeName,
            AssemblyGraph &graph) {
        return addSegmentPair(nodeName, 0, Sequence(), graph);
    }

    static bandage::Expected<OrientedNode> getNode(const std::string &name,
                                                   AssemblyGraph &graph) {
        auto nodeIt = graph.m_deBruijnGraphNodes.find(name);
        if (nodeIt == graph.m_deBruijnGraphNodes.end()) {
            auto nodeOrErr = addSegmentPair(name, graph);
            if (!nodeOrErr)
                return nodeOrErr.takeError();
            nodeIt = graph.m_deBruijnGraphNodes.find(name);
        }

        return orientationOf(name, *nodeIt);
    }

    static bandage::Expected<AssemblyGraph::MadeLink> addLink(const std::string &fromNode,
                                                              const std::string &toNode,
                                                              AssemblyGraph &graph,
                                                              int overlap,
                                                              EdgeOverlapType overlapType,
                                                              std::string_view overlapKey = {}) {
        OrientedNode fromNodePtr, toNodePtr;

        if (auto nodeOrErr = getNode(fromNode, graph))
            fromNodePtr = *nodeOrErr;
        else
            return nodeOrErr.takeError();

        if (auto nodeOrErr = getNode(toNode, graph))
            toNodePtr = *nodeOrErr;
        else
            return nodeOrErr.takeError();

        return graph.makeLink(fromNodePtr, toNodePtr, overlap, overlapType, true, overlapKey);
    }

    class GFAAssemblyGraphBuilder : public AssemblyGraphBuilder {
      private:
        bandage::Expected<bool> handleSegment(const gfa::segment &record,
                                           AssemblyGraph &graph) {
            bool sequencesAreMissing = false;

            std::string nodeName{record.name};
            const auto &seq = record.seq;

            // We check to see if the node ended in a "+" or "-".
            // If so, we assume that is giving the orientation and leave it.
            // And if it doesn't end in a "+" or "-", we assume "+" and add
            // that to the node name.
            if (nodeName.back() != '+' && nodeName.back() != '-')
                nodeName.push_back('+');

            // GFA can use * to indicate that the sequence is not in the
            // file.  In this case, try to use the LN tag for length.
            // If there is a sequence, then the LN tag will be ignored.
            size_t length = seq.size();
            Sequence sequence;
            const bool sequenceMissing = !length || (length == 1 && seq[0] == '*');
            if (sequenceMissing) {
                auto lnTag = gfa::getTag<int64_t>("LN", record.tags);
                if (lnTag) {
                    if (*lnTag < 0)
                        return bandage::createStringError(
                                "Negative LN tag on segment " + std::string(record.name));
                    length = size_t(*lnTag);
                }
            }
            if (length > DeBruijnNode::MaxLength)
                return bandage::createStringError(
                        "Segment " + std::string(record.name) + " is longer than " +
                        std::to_string(DeBruijnNode::MaxLength) + " bp");
            if (sequenceMissing) {
                sequencesAreMissing = true;
                sequence = Sequence(length, /* allNs */ true);
            } else
                sequence = Sequence{seq};

            double nodeDepth = 0;
            if (auto dpTag = gfa::getNumericTag("DP", record.tags)) {
                graph.m_depthTag = "DP";
                nodeDepth = *dpTag;
            } else if (auto dpTag = gfa::getNumericTag("dp", record.tags)) {
                graph.m_depthTag = "DP";
                nodeDepth = *dpTag;
            } else if (auto kaTag = gfa::getNumericTag("ka", record.tags)) {
                graph.m_depthTag = "ka";
                nodeDepth = *kaTag;
            } else if (auto rdTag = gfa::getTag<int64_t>("rd", record.tags)) {
                graph.m_depthTag = "rd";
                nodeDepth = *rdTag + 1;
            } else if (auto kcTag = gfa::getTag<int64_t>("KC", record.tags)) {
                graph.m_depthTag = "KC";
                nodeDepth = double(*kcTag) / double(length);
            } else if (auto rcTag = gfa::getTag<int64_t>("RC", record.tags)) {
                graph.m_depthTag = "RC";
                nodeDepth = double(*rcTag) / double(length);
            } else if (auto fcTag = gfa::getTag<int64_t>("FC", record.tags)) {
                graph.m_depthTag = "FC";
                nodeDepth = double(*fcTag) / double(length);
            }

            // FIXME: get rid of copies and QString's
            auto nodeOrErr = addSegmentPair(nodeName, nodeDepth, sequence, graph);
            if (!nodeOrErr)
                return nodeOrErr.takeError();

            OrientedNode node = orientationOf(nodeName, *nodeOrErr);
            auto [hasCustomColors, hasCustomLabels] =
                    handleStandardGFANodeTags(node, node.reverse(), record.tags, graph);
            hasCustomColours_ |= hasCustomColors;
            hasCustomLabels_ |= hasCustomLabels;

            return sequencesAreMissing;
        }

        bandage::Error handleLink(const gfa::link &record,
                               AssemblyGraph &graph) {
            std::string fromNode{record.lhs};
            fromNode.push_back(record.lhs_revcomp ? '-' : '+');
            std::string toNode{record.rhs};
            toNode.push_back(record.rhs_revcomp ? '-' : '+');

            const auto &overlap = record.overlap;
            std::string overlapKey;
            size_t overlapLength = 0;
            // An empty overlap is the unspecified "*", not a zero-length match.
            if (overlap.empty()) {
                overlapKey = "*";
            } else if (overlap.size() > 1 || overlap.front().op != 'M') {
                hasComplexOverlaps_ = true;
                for (const auto &op : overlap) {
                    overlapKey += std::to_string(op.count);
                    overlapKey.push_back(op.op);
                }
            } else {
                overlapLength = overlap.front().count;
            }

            AssemblyGraph::MadeLink made;
            if (auto madeOrErr = addLink(fromNode, toNode, graph,
                                         static_cast<int>(overlapLength), EXACT_OVERLAP,
                                         overlapKey))
                made = *madeOrErr;
            else
                return madeOrErr.takeError();

            hasCustomColours_ |=
                    handleStandardGFAEdgeTags(made.edge, made.reversed, record.tags, graph,
                                              !made.created);

            return bandage::Error::success();
        }

        bandage::Error handleGapLink(const gfa::gaplink &record,
                                  AssemblyGraph &graph,
                                  bool isLink = false) {
            // FIXME: get rid of severe duplication!
            std::string fromNode{record.lhs};
            fromNode.push_back(record.lhs_revcomp ? '-' : '+');
            std::string toNode{record.rhs};
            toNode.push_back(record.rhs_revcomp ? '-' : '+');

            std::string overlapKey;
            int overlap = 0;
            EdgeOverlapType overlapType;
            if (isLink) {
                // The gap is not an overlap. Keep the link, and write "*"
                // rather than the distance as a match.
                overlapType = EXTRA_LINK;
                overlapKey = "*";
            } else if (record.distance == std::numeric_limits<int64_t>::min()) {
                overlapType = JUMP;
                overlapKey = "*";
            } else {
                overlapType = JUMP;
                overlap = static_cast<int>(record.distance);
            }

            AssemblyGraph::MadeLink made;
            if (auto madeOrErr = addLink(fromNode, toNode, graph, overlap, overlapType, overlapKey))
                made = *madeOrErr;
            else
                return madeOrErr.takeError();

            // A new link takes every tag. An existing one is the other
            // direction or a repeat record, so only empty colours are filled.
            hasCustomColours_ |=
                    handleStandardGFAEdgeTags(made.edge, made.reversed, record.tags, graph,
                                              !made.created);

            const char *colour = isLink ? "green" : "red";
            auto style = isLink ? Qt::DotLine : Qt::DashLine;
            if (!graph.hasCustomColour(made.edge, made.reversed))
                graph.setCustomColour(made.edge, colour, made.reversed);
            if (!graph.hasCustomStyle(made.edge))
                graph.setCustomStyle(made.edge, style);

            return bandage::Error::success();
        }

        bandage::Error handlePath(const gfa::path &record,
                               AssemblyGraph &graph) {
            std::vector<OrientedNode> pathNodes;
            pathNodes.reserve(record.segments.size());

            for (const auto &node: record.segments) {
                auto nodeIt = graph.m_deBruijnGraphNodes.find(node);
                if (nodeIt == graph.m_deBruijnGraphNodes.end())
                    return bandage::createStringError(bandage::Twine("malformed path string for path '")
                                               + record.name + "', invalid node in path: " + node);

                pathNodes.push_back(orientationOf(node, nodeIt.value()));
            }
            Path p(Path::makeFromOrderedNodes(pathNodes, false));
            if (p.nodes().size() != pathNodes.size()) {
                // We were unable to build path through the graph, likely the input
                // file is invalid
                return bandage::createStringError(bandage::Twine("malformed path string for path '")
                                               + record.name + "', cannot reconstruct path through the graph");
            }

            graph.m_deBruijnGraphPaths.emplace(record.name, std::move(p));

            return bandage::Error::success();
        }

        bandage::Error handleWalk(const gfa::walk &record,
                               AssemblyGraph &graph) {
            std::vector<OrientedNode> walkNodes;
            walkNodes.reserve(record.Walk.size());

            for (const auto &node: record.Walk) {
                char orientation = node.front();
                std::string nodeName;
                nodeName.reserve(node.size());
                nodeName = node.substr(1);
                if (orientation == '>')
                    nodeName.push_back('+');
                else if (orientation == '<')
                    nodeName.push_back('-');
                else
                    return bandage::createStringError(bandage::Twine("invalid walk string: ") + node);

                auto nodeIt = graph.m_deBruijnGraphNodes.find(nodeName);
                if (nodeIt == graph.m_deBruijnGraphNodes.end())
                    return bandage::createStringError(bandage::Twine("malformed path string for walk '")
                                               + record.SeqId + "', invalid node in path: " + node);

                walkNodes.push_back(orientationOf(nodeName, nodeIt.value()));
            }

            Path p(Path::makeFromOrderedNodes(walkNodes, false));
            if (p.nodes().size() != walkNodes.size()) {
                // We were unable to build path through the graph, likely the input
                // file is invalid
                return bandage::createStringError(bandage::Twine("malformed walk string for walk '")
                                               + record.SeqId + "', cannot reconstruct path through the graph");
            }

            uint64_t len = static_cast<uint64_t>(std::max<int>(0, p.getLength()));
            uint64_t seqStart = record.SeqStart ? *record.SeqStart : 0;
            uint64_t seqEnd = record.SeqEnd ? *record.SeqEnd : (seqStart + len);

            std::string walkKey = std::string(record.SampleId) + "#"
                                + std::to_string(record.HapIndex) + "#"
                                + std::string(record.SeqId);
            if (graph.m_deBruijnGraphWalks.find(walkKey) != graph.m_deBruijnGraphWalks.end()) {
                if (record.SeqStart || record.SeqEnd) {
                    std::string rangedKey = walkKey + ":" + std::to_string(seqStart) + "-" + std::to_string(seqEnd);
                    if (graph.m_deBruijnGraphWalks.find(rangedKey) == graph.m_deBruijnGraphWalks.end()) {
                        walkKey = std::move(rangedKey);
                    } else {
                        int suffix = 2;
                        while (graph.m_deBruijnGraphWalks.find(rangedKey + "#" + std::to_string(suffix)) != graph.m_deBruijnGraphWalks.end())
                            ++suffix;
                        walkKey = rangedKey + "#" + std::to_string(suffix);
                    }
                } else {
                    int suffix = 2;
                    while (graph.m_deBruijnGraphWalks.find(walkKey + "#" + std::to_string(suffix)) != graph.m_deBruijnGraphWalks.end())
                        ++suffix;
                    walkKey = walkKey + "#" + std::to_string(suffix);
                }
            }

            graph.m_deBruijnGraphWalks.emplace(std::move(walkKey),
                                               Walk{std::string(record.SampleId),
                                                   seqStart, seqEnd, record.HapIndex,
                                                   std::move(p),
                                                   std::string(record.SeqId),
                                                   record.SeqStart.has_value(),
                                                   record.SeqEnd.has_value()});

            return bandage::Error::success();
        }

    public:
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;

            bool sequencesAreMissing = false;

            std::unique_ptr<std::remove_pointer<gzFile>::type, decltype(&gzclose)>
                    fp(gzopen(fileName_.toStdString().c_str(), "r"), gzclose);
            if (!fp)
                return bandage::createStringError("failed to open file: " + fileName_.toStdString());

            size_t i = 0;
            char *line = nullptr;
            size_t len = 0;
            ssize_t read;
            while ((read = gzgetline(&line, &len, fp.get())) != -1) {
                if (read <= 1)
                    continue; // skip empty lines

                auto result = gfa::parseRecord(line, read - 1);
                if (!result)
                    continue;

                bandage::Error E =
                        std::visit([&](const auto &record) {
                               using T = std::decay_t<decltype(record)>;
                               if constexpr (std::is_same_v<T, gfa::segment>) {
                                   if (auto valueOrError = handleSegment(record, graph))
                                       sequencesAreMissing |= *valueOrError;
                                   else
                                       return valueOrError.takeError();
                               } else if constexpr (std::is_same_v<T, gfa::link>) {
                                   if (auto E = handleLink(record, graph))
                                       return E;
                               } else if constexpr (std::is_same_v<T, gfa::gaplink>) {
                                   if (auto E = handleGapLink(record, graph, jumpsAsLinks_))
                                       return E;
                               } else if constexpr (std::is_same_v<T, gfa::path>) {
                                   if (auto E = handlePath(record, graph))
                                       return E;
                               } else if constexpr (std::is_same_v<T, gfa::walk>) {
                                   if (auto E = handleWalk(record, graph))
                                       return E;
                               }
                               return bandage::Error(bandage::Error::success());
                           },
                           *result);
                if (E)
                    return E;
            }

            graph.m_sequencesLoadedFromFasta = NOT_TRIED;
            if (sequencesAreMissing)
                attemptToLoadSequencesFromFasta(graph);

            return bandage::Error::success();
        }
    };

    static void insertMissingSignedKeys(AssemblyGraph &graph) {
        std::vector<DeBruijnNode *> nodes;
        for (DeBruijnNode *node : graph.nodes())
            nodes.push_back(node);
        for (DeBruijnNode *node : nodes) {
            const std::string base(node->getNameWithoutSign());
            if (!graph.m_deBruijnGraphNodes.count(base + "+"))
                graph.m_deBruijnGraphNodes.emplace(base + "+", node);
            if (!graph.m_deBruijnGraphNodes.count(base + "-"))
                graph.m_deBruijnGraphNodes.emplace(base + "-", node);
        }
    }

    class FastaAssemblyGraphBuilder : public AssemblyGraphBuilder {
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        // This function adjusts a node name to make sure it is valid for use in Bandage.
        [[nodiscard]] static QString cleanNodeName(QString name) {
            //Replace whitespace with underscores
            name = name.replace(QRegularExpression("\\s"), "_");

            //Remove any commas.
            name = name.replace(",", "");

            //Remove any trailing + or -.
            if (name.endsWith('+') || name.endsWith('-'))
                name.chop(1);

            return name;
        }

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "";

            std::vector<QString> names;
            std::vector<QByteArray> sequences;
            utils::readFastaFile(fileName_, names, sequences);

            std::vector<QString> circularNodeNames;
            for (size_t i = 0; i < names.size(); ++i) {
                QString name = names[i];
                QString lowerName = name.toLower();
                double depth = 1.0;
                Sequence sequence{sequences[i]};

                // Check to see if the node name matches the Velvet/SPAdes contig
                // format.  If so, we can get the depth and node number.
                QStringList thisNodeDetails = name.split("_");
                if (thisNodeDetails.size() >= 6 && thisNodeDetails[2] == "length" && thisNodeDetails[4] == "cov") {
                    name = thisNodeDetails[1];
                    depth = thisNodeDetails[5].toDouble();
                    graph.m_depthTag = "KC";
                }

                    // Check to see if the name matches SKESA format, in which case we can get the depth and node number.
                else if (thisNodeDetails.size() >= 3 && thisNodeDetails[0] == "Contig" &&
                         thisNodeDetails[1].toInt() > 0) {
                    name = thisNodeDetails[1];
                    bool ok;
                    double convertedDepth = thisNodeDetails[2].toDouble(&ok);
                    if (ok)
                        depth = convertedDepth;
                    graph.m_depthTag = "KC";
                }

                    // If it doesn't match, then we will use the sequence name up to the first space.
                else {
                    QStringList nameParts = name.split(" ");
                    if (!nameParts.empty())
                        name = nameParts[0];
                }

                name = cleanNodeName(name);
                name = QString::fromStdString(graph.getUniqueNodeName(name.toStdString()) + "+");

                //  Look for "depth=" and "circular=" in the full header and use them if possible.
                if (lowerName.contains("depth=")) {
                    QString depthString = lowerName.split("depth=")[1];
                    if (depthString.contains("x"))
                        depthString = depthString.split("x")[0];
                    else
                        depthString = depthString.split(" ")[0];
                    bool ok;
                    double depthFromString = depthString.toFloat(&ok);
                    if (ok)
                        depth = depthFromString;
                }
                if (lowerName.contains("circular=true"))
                    circularNodeNames.push_back(name);

                // SKESA circularity
                if (thisNodeDetails.size() == 4 and thisNodeDetails[3] == "Circ")
                    circularNodeNames.push_back(name);

                if (name.length() < 1)
                    return bandage::createStringError("load error");

                auto node = createStrandNode(name, depth, sequence);
                graph.m_deBruijnGraphNodes.emplace(name.toStdString(), node);
            }
            insertMissingSignedKeys(graph);

            // For any circular nodes, make an edge connecting them to themselves.
            for (const auto &circularNodeName: circularNodeNames) {
                graph.createDeBruijnEdge(circularNodeName.toStdString(), circularNodeName.toStdString(), 0, EXACT_OVERLAP);
            }

            return bandage::Error::success();
        }
    };

    class FastgAssemblyGraphBuilder : public AssemblyGraphBuilder {
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "KC";

            QFile inputFile(fileName_);
            if (inputFile.open(QIODevice::ReadOnly)) {
                std::vector<QString> edgeStartingNodeNames;
                std::vector<QString> edgeEndingNodeNames;
                DeBruijnNode *node = nullptr;
                bool sequenceIsPositive = true;
                QByteArray sequenceBytes;
                // FASTG has a record for each strand. Both names point at one
                // node; only the positive record's sequence is stored.
                std::unordered_set<std::string> seenRecords;
                auto commitSequence = [&]() {
                    if (node == nullptr || sequenceBytes.isEmpty())
                        return;
                    if (sequenceIsPositive)
                        assignSequence(graph, node, Sequence(sequenceBytes));
                    else if (node->getSequence().empty())
                        assignSequence(graph, node, Sequence(sequenceBytes).GetReverseComplement());
                    sequenceBytes.clear();
                };

                QTextStream in(&inputFile);
                while (!in.atEnd()) {
                    QString nodeName;
                    double nodeDepth;

                    QString line = in.readLine();

                    //If the line starts with a '>', then we are beginning a new node.
                    if (line.startsWith(">")) {
                        commitSequence();
                        line.remove(0, 1); //Remove '>' from start
                        line.chop(1); //Remove ';' from end
                        QStringList nodeDetails = line.split(":");

                        const QString &thisNode = nodeDetails.at(0);

                        //A single quote as the last character indicates a negative node.
                        bool negativeNode = thisNode.at(thisNode.size() - 1) == '\'';

                        QStringList thisNodeDetails = thisNode.split("_");

                        if (thisNodeDetails.size() < 6)
                            return bandage::createStringError("load error");

                        nodeName = thisNodeDetails.at(1);
                        if (negativeNode)
                            nodeName += "-";
                        else
                            nodeName += "+";
                        const std::string signedName = nodeName.toStdString();
                        if (!seenRecords.insert(signedName).second)
                            return bandage::createStringError("load error");

                        QString nodeDepthString = thisNodeDetails.at(5);
                        if (negativeNode) {
                            //It may be necessary to remove a single quote from the end of the depth
                            if (nodeDepthString.at(nodeDepthString.size() - 1) == '\'')
                                nodeDepthString.chop(1);
                        }
                        nodeDepth = nodeDepthString.toDouble();

                        auto existing = graph.m_deBruijnGraphNodes.find(signedName);
                        if (existing == graph.m_deBruijnGraphNodes.end()) {
                            node = createStrandNode(nodeName, nodeDepth, {});
                            insertSegmentKeys(graph, node);
                        } else {
                            node = existing.value();
                        }
                        sequenceIsPositive = !negativeNode;
                        if (sequenceIsPositive)
                            node->setDepth(nodeDepth);

                        //The second part of nodeDetails is a comma-delimited list of edge nodes.
                        //Edges aren't made right now (because the other node might not yet exist),
                        //so they are saved into vectors and made after all the nodes have been made.
                        if (nodeDetails.size() == 1 || nodeDetails.at(1).isEmpty())
                            continue;
                        QStringList edgeNodes = nodeDetails.at(1).split(",");
                        for (auto edgeNode: edgeNodes) {
                            QChar lastChar = edgeNode.at(edgeNode.size() - 1);
                            bool negativeNode = false;
                            if (lastChar == '\'') {
                                negativeNode = true;
                                edgeNode.chop(1);
                            }
                            QStringList edgeNodeDetails = edgeNode.split("_");

                            if (edgeNodeDetails.size() < 2)
                                return bandage::createStringError("load error");

                            QString edgeNodeName = edgeNodeDetails.at(1);
                            if (negativeNode)
                                edgeNodeName += "-";
                            else
                                edgeNodeName += "+";

                            edgeStartingNodeNames.push_back(nodeName);
                            edgeEndingNodeNames.push_back(edgeNodeName);
                        }
                    }

                        //If the line does not start with a '>', then this line is part of the
                        //sequence for the last node.
                    else {
                        sequenceBytes.push_back(line.simplified().toLocal8Bit());
                    }
                }
                commitSequence();

                inputFile.close();

                insertMissingSignedKeys(graph);


                //Create all of the edges.
                for (size_t i = 0; i < edgeStartingNodeNames.size(); ++i) {
                    QString node1Name = edgeStartingNodeNames[i];
                    QString node2Name = edgeEndingNodeNames[i];
                    graph.createDeBruijnEdge(node1Name.toStdString(), node2Name.toStdString());
                }
            }

            graph.autoDetermineAllEdgesExactOverlap();

            if (graph.m_deBruijnGraphNodes.empty())
                return bandage::createStringError("load error");

            return bandage::Error::success();
        }
    };

// This function builds a graph from an ASQG file.  Bandage expects edges to
// conform to its expectation: overlaps are only at the ends of sequences and
// always have the same length in each of the two sequences.  It will not load
// edges which fail to meet this expectation.  The function's return value is
// the number of edges which could not be loaded.
    class AsqgAssemblyGraphBuilder : public AssemblyGraphBuilder {
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "";

            int badEdgeCount = 0;

            QFile inputFile(fileName_);
            if (inputFile.open(QIODevice::ReadOnly)) {
                std::vector<QString> edgeStartingNodeNames;
                std::vector<QString> edgeEndingNodeNames;
                std::vector<int> edgeOverlaps;

                QTextStream in(&inputFile);
                while (!in.atEnd()) {
                    QString line = in.readLine();

                    QStringList lineParts = line.split(QRegularExpression("\t"));
                    if (lineParts.empty())
                        continue;

                    // Lines beginning with "VT" are sequence (node) lines
                    if (lineParts.at(0) == "VT") {
                        if (lineParts.size() < 3)
                            return bandage::createStringError("load error");

                        // We treat all nodes in this file as positive nodes and add "+" to the end of their names.
                        QString nodeName = lineParts.at(1);
                        if (nodeName.isEmpty())
                            nodeName = "node";
                        nodeName += "+";

                        Sequence sequence{lineParts.at(2).toLocal8Bit()};
                        int length = static_cast<int>(sequence.size());

                        // ASQG files don't seem to include depth, so just set this to one for every node.
                        double nodeDepth = 1.0;

                        auto node = createStrandNode(nodeName, nodeDepth, sequence, length);
                        graph.m_deBruijnGraphNodes.emplace(nodeName.toStdString(), node);
                    }
                        // Lines beginning with "ED" are edge lines
                    else if (lineParts.at(0) == "ED") {
                        // Edges aren't made now, in case their sequence hasn't yet been specified.
                        // Instead, we save the starting and ending nodes and make the edges after
                        // we're done looking at the file.
                        if (lineParts.size() < 2)
                            return bandage::createStringError("load error");

                        QStringList edgeParts = lineParts[1].split(" ");
                        if (edgeParts.size() < 8)
                            return bandage::createStringError("load error");

                        QString s1Name = edgeParts.at(0);
                        QString s2Name = edgeParts.at(1);
                        int s1OverlapStart = edgeParts.at(2).toInt();
                        int s1OverlapEnd = edgeParts.at(3).toInt();
                        int s1Length = edgeParts.at(4).toInt();
                        int s2OverlapStart = edgeParts.at(5).toInt();
                        int s2OverlapEnd = edgeParts.at(6).toInt();
                        int s2Length = edgeParts.at(7).toInt();

                        //We want the overlap region of s1 to be at the end of the node sequence.  If it isn't, we use the
                        //negative node and flip the overlap coordinates.
                        if (s1OverlapEnd == s1Length - 1)
                            s1Name += "+";
                        else {
                            s1Name += "-";
                            int newOverlapStart = s1Length - s1OverlapEnd - 1;
                            int newOverlapEnd = s1Length - s1OverlapStart - 1;
                            s1OverlapStart = newOverlapStart;
                            s1OverlapEnd = newOverlapEnd;
                        }

                        //We want the overlap region of s2 to be at the start of the node sequence.  If it isn't, we use the
                        //negative node and flip the overlap coordinates.
                        if (s2OverlapStart == 0)
                            s2Name += "+";
                        else {
                            s2Name += "-";
                            int newOverlapStart = s2Length - s2OverlapEnd - 1;
                            int newOverlapEnd = s2Length - s2OverlapStart - 1;
                            s2OverlapStart = newOverlapStart;
                            s2OverlapEnd = newOverlapEnd;
                        }

                        int s1OverlapLength = s1OverlapEnd - s1OverlapStart + 1;
                        int s2OverlapLength = s2OverlapEnd - s2OverlapStart + 1;

                        //If the overlap between the two nodes is in agreement and the overlap regions extend to the ends of the
                        //nodes, then we will make the edge.
                        if (s1OverlapLength == s2OverlapLength && s1OverlapEnd == s1Length - 1 && s2OverlapStart == 0) {
                            edgeStartingNodeNames.push_back(s1Name);
                            edgeEndingNodeNames.push_back(s2Name);
                            edgeOverlaps.push_back(s1OverlapLength);
                        } else
                            ++badEdgeCount;
                    }
                }

                insertMissingSignedKeys(graph);

                //Create all of the edges.
                for (size_t i = 0; i < edgeStartingNodeNames.size(); ++i) {
                    QString node1Name = edgeStartingNodeNames[i];
                    QString node2Name = edgeEndingNodeNames[i];
                    int overlap = edgeOverlaps[i];
                    graph.createDeBruijnEdge(node1Name.toStdString(), node2Name.toStdString(), overlap, EXACT_OVERLAP);
                }
            }

            if (graph.m_deBruijnGraphNodes.empty())
                return bandage::createStringError("load error");

            if (badEdgeCount)
                return bandage::createStringError("load error");

            return bandage::Error::success();
        }
    };

    class TrinityAssemblyGraphBuilder : public AssemblyGraphBuilder {
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "";

            std::vector<QString> names;
            std::vector<QByteArray> sequences;
            utils::readFastaFile(fileName_, names, sequences);

            std::vector<QString> edgeStartingNodeNames;
            std::vector<QString> edgeEndingNodeNames;

            for (size_t i = 0; i < names.size(); ++i) {
                QString name = names[i];
                Sequence sequence{sequences[i]};

                //The header can come in a few different formats:
                // TR1|c0_g1_i1 len=280 path=[274:0-228 275:229-279] [-1, 274, 275, -2]
                // TRINITY_DN31_c1_g1_i1 len=301 path=[279:0-300] [-1, 279, -2]
                // GG1|c0_g1_i1 len=302 path=[1:0-301]
                // comp0_c0_seq1 len=286 path=[6:0-285]
                // c0_g1_i1 len=363 path=[119:0-185 43:186-244 43:245-303 43:304-362]

                //The node names will begin with a string that contains everything
                //up to the component number (e.g. "c0"), in the same format as it is
                //in the Trinity.fasta file.  If the node name begins with "TRINITY_DN"
                //or "TRINITY_GG", "TR" or "GG", then that will be trimmed off.

                if (name.length() < 4)
                    return bandage::createStringError("load error");

                int componentStartIndex = name.indexOf(QRegularExpression("c\\d+_"));
                int componentEndIndex = name.indexOf("_", componentStartIndex);

                if (componentStartIndex < 0 || componentEndIndex < 0)
                    return bandage::createStringError("load error");

                QString component = name.left(componentEndIndex);
                if (component.startsWith("TRINITY_DN") || component.startsWith("TRINITY_GG"))
                    component = component.remove(0, 10);
                else if (component.startsWith("TR") || component.startsWith("GG"))
                    component = component.remove(0, 2);

                if (component.length() < 2)
                    return bandage::createStringError("load error");

                int pathStartIndex = name.indexOf("path=[") + 6;
                int pathEndIndex = name.indexOf("]", pathStartIndex);
                if (pathStartIndex < 0 || pathEndIndex < 0)
                    return bandage::createStringError("load error");
                int pathLength = pathEndIndex - pathStartIndex;
                QString path = name.mid(pathStartIndex, pathLength);
                if (path.size() == 0)
                    return bandage::createStringError("load error");

                QStringList pathParts = path.split(" ");

                //Each path part is a node
                QString previousNodeName;
                for (int i = 0; i < pathParts.length(); ++i) {
                    const QString &pathPart = pathParts.at(i);
                    QStringList nodeParts = pathPart.split(":");
                    if (nodeParts.size() < 2)
                        return bandage::createStringError("load error");

                    //Most node numbers will be formatted simply as the number, but some
                    //(I don't know why) have '@' and the start and '@!' at the end.  In
                    //these cases, we must strip those extra characters off.
                    QString nodeNumberString = nodeParts.at(0);
                    if (nodeNumberString.at(0) == '@')
                        nodeNumberString = nodeNumberString.mid(1, nodeNumberString.length() - 3);

                    QString nodeName = component + "_" + nodeNumberString + "+";

                    //If the node doesn't yet exist, make it now.
                    if (!graph.m_deBruijnGraphNodes.count(nodeName.toStdString())) {
                        const QString &nodeRange = nodeParts.at(1);
                        QStringList nodeRangeParts = nodeRange.split("-");

                        if (nodeRangeParts.size() < 2)
                            return bandage::createStringError("load error");

                        int nodeRangeStart = nodeRangeParts.at(0).toInt();
                        int nodeRangeEnd = nodeRangeParts.at(1).toInt();

                        Sequence nodeSequence = sequence.Subseq(nodeRangeStart, nodeRangeEnd + 1);

                        auto node = createStrandNode(nodeName, 1.0, nodeSequence);
                        graph.m_deBruijnGraphNodes.emplace(nodeName.toStdString(), node);
                    }

                    //Remember to make an edge for the previous node to this one.
                    if (i > 0) {
                        edgeStartingNodeNames.push_back(previousNodeName);
                        edgeEndingNodeNames.push_back(nodeName);
                    }
                    previousNodeName = nodeName;
                }
            }

            insertMissingSignedKeys(graph);

            //Create all of the edges.  The createDeBruijnEdge function checks for
            //duplicates, so it's okay if we try to add the same edge multiple times.
            for (size_t i = 0; i < edgeStartingNodeNames.size(); ++i) {
                QString node1Name = edgeStartingNodeNames[i];
                QString node2Name = edgeEndingNodeNames[i];
                graph.createDeBruijnEdge(node1Name.toStdString(), node2Name.toStdString());
            }

            graph.setAllEdgesExactOverlap(0);

            if (graph.m_deBruijnGraphNodes.empty())
                return bandage::createStringError("load error");

            return bandage::Error::success();
        }
    };

    class LoganBaseAssemblyGraphBuilder : public AssemblyGraphBuilder {
      protected:
        template<typename Out>
        static void split(const std::string_view s, const std::string_view delims, Out result,
                   bool compress = false) {
            size_t last_pos = 0;
            for (size_t i = 0; i < s.size(); ++i) {
                if (delims.find(s[i]) == delims.npos)
                    continue;
                auto item = s.substr(last_pos, i - last_pos);
                if (!compress || item.size() > 0)
                    *result++ = item;
                last_pos = i + 1;
            }

            if (last_pos != s.size()) {
                auto item = s.substr(last_pos);
                if (!compress || item.size() > 0)
                    *result++ = item;
            }
        }

        static inline bandage::SmallVector<std::string_view, 4>
        split(const std::string_view s, const std::string_view delim,
              bool compress = false) {
            bandage::SmallVector<std::string_view, 4> elems;
            split(s, delim, std::back_inserter(elems), compress);
            return elems;
        }

        bandage::Error handleEntry(const kstring_t &name,
                                const kstring_t &seq,
                                const kstring_t &comment,
                                AssemblyGraph &graph) {
            bool sequencesAreMissing = false;

            std::string nodeName(name.s);
            if (nodeName.back() != '+' && nodeName.back() != '-')
                nodeName.push_back('+');

            auto underscorePos = nodeName.find_first_of('_');
            if (underscorePos == std::string::npos)
                return bandage::createStringError("Invalid sequence name: %s, no underscore", nodeName.c_str());
            nodeName = nodeName.substr(underscorePos + 1);

            Sequence sequence(seq.s);

            double nodeDepth = 0;
            std::string fromNode(nodeName), toNode;
            if (comment.s) {
                for (auto tag : split(comment.s, " ")) {
                    auto fields = split(tag, ":");
                    if (fields.empty())
                        continue;
                    if (fields.front() == "ka" && fields.size() == 3) {
                        nodeDepth = strtod(fields[2].data(), nullptr);
                    } else if (fields.front() == "L" && fields.size() == 4) {
                        if (fields[1].size() != 1 || fields[3].size() != 1)
                            return bandage::createStringError("Invalid tag: " + std::string(tag));
                        fromNode.back() = fields[1].front();

                        toNode.assign(fields[2]);
                        toNode.push_back(fields[3].front());

                        if (auto madeOrErr = addLink(fromNode, toNode, graph, 31, EXACT_OVERLAP)) {
                            if (!madeOrErr->created)
                                continue;
                        } else
                            return madeOrErr.takeError();
                    } else
                        return bandage::createStringError("Invalid tag: " + std::string(tag));
                }
            }

            // FIXME: get rid of copies and QString's
            auto nodeOrErr = addSegmentPair(nodeName, nodeDepth, sequence, graph);
            if (!nodeOrErr)
                return nodeOrErr.takeError();

            return bandage::Error::success();
        }

      public:
        using AssemblyGraphBuilder::AssemblyGraphBuilder;
    };

    class LoganZSTAssemblyGraphBuilder : public LoganBaseAssemblyGraphBuilder {
      private:
        struct zstdFile_s {
            FILE *fin;
            ZSTD_DCtx *dctx;
            void *bufIn;
            size_t bufInSize;
            void *bufOut;
            size_t bufOutSize;

            ZSTD_inBuffer input;
            ZSTD_outBuffer output;
            size_t readPos;

            zstdFile_s() {
                // Initialize zstd context and all buffers
                bufInSize = ZSTD_DStreamInSize();
                bufOutSize = ZSTD_DStreamOutSize();
                bufIn = malloc(bufInSize);
                bufOut = malloc(bufOutSize);
                dctx = ZSTD_createDCtx();
                readPos = 0;
                output = { bufOut, 0, 0 }; // Nothing here
                input = { bufIn, 0, 0 }; // Nothing here
            }

            ~zstdFile_s() {
                ZSTD_freeDStream(dctx);
                free(bufIn);
                free(bufOut);
            }
        };

        typedef struct zstdFile_s *zstdFile;

        static size_t zstdread(zstdFile_s *state, void *buf, size_t len) {
            // See if there is something in the output buffer that we can reuse
            if (state->readPos >= state->output.pos) { // nope
                size_t no_progress = 0;
                do {
                    // See if there is something in the input buffer
                    if (state->input.pos >= state->input.size) { // nope
                        // Read another input frame
                        size_t read = fread(state->bufIn, 1, state->bufInSize, state->fin);
                        if (read == 0)
                            return 0; // Nothing left anywhere
                        state->input = { state->bufIn, read, 0 };
                    }

                    // There is something in input buffer, go ahead and decompress it
                    state->output = { state->bufOut, state->bufOutSize, 0 };
                    state->readPos = 0;
                    size_t ret = ZSTD_decompressStream(state->dctx, &state->output, &state->input);
                    if (ZSTD_isError(ret)) {
                        fprintf(stderr,
                                "zstd decompression error, code: %zu, decription: %s", ret, ZSTD_getErrorName(ret));
                        return -1;
                    }
                    if (no_progress++ > 16) {
                        fprintf(stderr, "zlib decompression problem, no progress after %zu decompression calls", no_progress);
                        return -1;
                    }
                } while (state->output.pos == 0);
            }

            len = std::min(len, state->output.pos - state->readPos);
            memcpy(buf, (uint8_t *)state->output.dst + state->readPos, len);
            state->readPos += len;
            return len;
        }

        KSEQ_INIT(zstdFile, zstdread)

    public:
        using LoganBaseAssemblyGraphBuilder::LoganBaseAssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "ka";

            bool sequencesAreMissing = false;

            std::unique_ptr<FILE, decltype(&fclose)>
                    fin(fopen(fileName_.toStdString().c_str(), "rb"), fclose);
            if (!fin)
                return bandage::createStringError("failed to open file: " + fileName_.toStdString());

            zstdFile_s fp;
            fp.fin = fin.get();

            std::unique_ptr<kseq_t, decltype(&kseq_destroy)>
                    seq(kseq_init(&fp), kseq_destroy);
            int l = - 1;
            while ((l = kseq_read(seq.get())) >= 0) {
                if (auto E = handleEntry(seq->name, seq->seq, seq->comment, graph))
                    return E;
            }

            graph.m_sequencesLoadedFromFasta = NOT_TRIED;
            return bandage::Error::success();
        }
    };

    class LoganGZAssemblyGraphBuilder : public LoganBaseAssemblyGraphBuilder {
      private:
        KSEQ_INIT(gzFile, gzread)

    public:
        using LoganBaseAssemblyGraphBuilder::LoganBaseAssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            graph.m_depthTag = "ka";

            bool sequencesAreMissing = false;

            std::unique_ptr<std::remove_pointer_t<gzFile>, decltype(&gzclose)>
                    fp(gzopen(fileName_.toStdString().c_str(), "r"), gzclose);
            if (!fp)
                return bandage::createStringError("failed to open file: " + fileName_.toStdString());

            std::unique_ptr<kseq_t, decltype(&kseq_destroy)>
                    seq(kseq_init(fp.get()), kseq_destroy);
            int l = - 1;
            while ((l = kseq_read(seq.get())) >= 0) {
                if (auto E = handleEntry(seq->name, seq->seq, seq->comment, graph))
                    return E;
            }

            graph.m_sequencesLoadedFromFasta = NOT_TRIED;
            return bandage::Error::success();
        }
    };

#ifdef BANDAGE_ENABLE_GBZ
    class GbzAssemblyGraphBuilder : public AssemblyGraphBuilder {
    public:
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &graph) override {
            graph.m_filename = fileName_;
            auto sessionRes = io::GbzSession::open(fileName_);
            if (!sessionRes)
                return bandage::createStringError(sessionRes.error());

            std::shared_ptr<io::GbzSession> session = std::move(*sessionRes);
            graph.setGbzSession(session);

            if (g_settings->graphScope == AROUND_REGION &&
                !g_settings->startingRegion.trimmed().isEmpty()) {
                auto regionRes = graph::GenomicRegion::parse(g_settings->startingRegion);
                if (!regionRes)
                    return bandage::createStringError(regionRes.error());

                return graph.sliceGbzRegion(*regionRes,
                                            uint32_t(g_settings->regionContextBp.val),
                                            g_settings->regionSnarlMode,
                                            uint64_t(g_settings->maxSliceNodes));
            }

            if (!session->isSqliteDb() &&
                session->totalNodes() > 0 &&
                session->totalNodes() <= uint64_t(g_settings->maxDirectGbzNodes)) {
                auto subRes = session->extractEntire(uint64_t(g_settings->maxDirectGbzNodes));
                if (!subRes)
                    return bandage::createStringError(subRes.error());

                return graph.populateFromGbzSubgraph(*subRes, /*isWindowSlice=*/false);
            }

            // Large .gbz or .gbz.db opened without an initial genomic region:
            // keep session ready so GUI/CLI can slice dynamically without OOM.
            return bandage::Error::success();
        }
    };
#else
    static bool checkFileIsGbzOrDb(const QString &fileName) {
        QFileInfo info(fileName);
        if (!info.isFile())
            return false;
        if (fileName.endsWith(".gbz", Qt::CaseInsensitive) ||
            fileName.endsWith(".gbz.db", Qt::CaseInsensitive) ||
            fileName.endsWith(".gbz-base", Qt::CaseInsensitive))
            return true;
        QFile f(fileName);
        if (!f.open(QIODevice::ReadOnly))
            return false;
        QByteArray magic = f.read(16);
        if (magic.startsWith("GBZ "))
            return true;
        return magic == QByteArray("SQLite format 3\0", 16) &&
               fileName.endsWith(".db", Qt::CaseInsensitive);
    }

    class GbzDisabledAssemblyGraphBuilder : public AssemblyGraphBuilder {
    public:
        using AssemblyGraphBuilder::AssemblyGraphBuilder;

        bandage::Error build(AssemblyGraph &) override {
            return bandage::createStringError(
                "This build of BandageNG was compiled without GBZ support (rebuild with -DBANDAGE_ENABLE_GBZ=ON).");
        }
    };
#endif

    std::unique_ptr<AssemblyGraphBuilder>
    AssemblyGraphBuilder::get(const QString &fullFileName) {
        std::unique_ptr<AssemblyGraphBuilder> res;

#ifdef BANDAGE_ENABLE_GBZ
        if (io::GbzSession::isGbzOrDbFile(fullFileName))
            res.reset(new GbzAssemblyGraphBuilder(fullFileName));
        else
#else
        if (checkFileIsGbzOrDb(fullFileName))
            res.reset(new GbzDisabledAssemblyGraphBuilder(fullFileName));
        else
#endif
        if (checkFileIsGfa(fullFileName))
            res.reset(new GFAAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsLoganCompressed(fullFileName))
            res.reset(new LoganZSTAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsLogan(fullFileName))
            res.reset(new LoganGZAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsFastG(fullFileName))
            res.reset(new FastgAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsTrinityFasta(fullFileName))
            res.reset(new TrinityAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsAsqg(fullFileName))
            res.reset(new AsqgAssemblyGraphBuilder(fullFileName));
        else if (checkFileIsFasta(fullFileName))
            res.reset(new FastaAssemblyGraphBuilder(fullFileName));

        return res;
    }

}
